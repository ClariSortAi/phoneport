// PhonePort GPL-3.0-or-later. Model Context Protocol server over standard input and
// output. It adds no input path of its own: every action is built as a command batch and
// runs through Plan and Program.Execute, with the same identity and release checks.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;

// A JSON-RPC protocol error (unknown method, unknown tool). A tool that fails while it runs
// returns a normal result with isError instead, so the agent can read why.
sealed class McpError : Exception {
    internal readonly int Code;
    internal McpError(int code,string message):base(message) { Code=code; }
}

// Standard input as Serve reads it, passed through unchanged. Receiving is true from the moment a
// read returns bytes until the reader asks for more with no part of a line left over (the last byte
// it got was a line feed). Serve does not step aside for an update while it is true, so a request
// line is never cut off halfway. Bytes the client has not written yet cannot be seen.
sealed class InputWatch : Stream {
    readonly Stream inner;
    volatile bool receiving;
    bool lineEnded=true;
    internal InputWatch(Stream inner) { this.inner=inner; }
    internal bool Receiving { get { return receiving; } }
    public override int Read(byte[] buffer,int offset,int count) {
        receiving=!lineEnded;
        int read=inner.Read(buffer,offset,count);
        if(read>0) { lineEnded=buffer[offset+read-1]==(byte)'\n';receiving=true; }
        return read;
    }
    public override bool CanRead { get { return true; } }
    public override bool CanSeek { get { return false; } }
    public override bool CanWrite { get { return false; } }
    public override long Length { get { throw new NotSupportedException(); } }
    public override long Position { get { throw new NotSupportedException(); } set { throw new NotSupportedException(); } }
    public override void Flush() { }
    public override long Seek(long offset,SeekOrigin origin) { throw new NotSupportedException(); }
    public override void SetLength(long value) { throw new NotSupportedException(); }
    public override void Write(byte[] buffer,int offset,int count) { throw new NotSupportedException(); }
}

sealed class McpServer {
    // Answered when the client asks for a protocol version this server does not know.
    internal const string Fallback="2025-06-18";
    static readonly string[] Versions={"2025-11-25","2025-06-18","2025-03-26","2024-11-05"};
    internal static readonly JavaScriptSerializer Json=new JavaScriptSerializer{MaxJsonLength=64*1024*1024};
    static readonly string[] BatchCommands={"tap","move","down","up","swipe","flick","home","wake","page","type","key","hold","wait","settle","changed"};
    // What a swipe and a flick do, in the instructions and the tool description alike. Facts seen
    // on phones on 2026-12-10: a short drag works; on iOS 26 a press holds only with Perform Touch
    // Gestures off; on iOS 27.2.1 a moving press is released after about 0.3 s with the switch on
    // or off; wheel scrolling works with it on and off on iOS 26 and with it off on iOS 27.2.1;
    // on iOS 26 no long press reached the phone; on iOS 27 a long-press menu was not tried.
    internal const string SwipeRule=
        "phoneport_swipe presses, drags and releases: use it for a slider, a slide-to-confirm control or moving an item. "+
        "A short drag works. A long held drag or a slide-to-confirm depends on the iPhone's iOS version: on iOS 26 the press holds when Perform Touch Gestures (Settings > Accessibility > Touch > AssistiveTouch) is off; "+
        "on iOS 27 the iPhone releases a moving press after about 0.3 s with the switch on or off, so the drag can stop partway. "+
        "Look at the picture afterwards, and do not repeat a failed slide-to-confirm. "+
        "To scroll a list or turn a page, call phoneport_swipe with flick true: a list moves by about the distance from start to end, as a finger moving that way would move it, and a sideways flick turns one page. "+
        "With PhonePort 1.1.0 or later and background input (the default), this scrolls with Perform Touch Gestures on or off (seen on iOS 26; on iOS 27.2.1 seen with it off). Otherwise a flick is sent as a fast drag, which scrolls a list only while Perform Touch Gestures is on. "+
        "On iOS 26 a long-press menu is not available (a 0.85 s press acted as a tap); on iOS 27 it was not tried.";
    // Added to the instructions with --foreground, where every flick is the fast drag.
    internal const string ForegroundFlick=
        "In this mode a flick is always sent as a fast drag: it scrolls a list only while Perform Touch Gestures is on. If the user has turned it off, a list does not move; tell the user that scrolling needs iosctl without --foreground. ";
    // What the host's model is told once, at the start. The sentence about how input is
    // delivered differs by mode, because it decides what the model should tell the user.
    internal static string Instructions(bool foreground) {
        return
        "PhonePort mirrors a real iPhone in a window on this Windows PC and sends mouse and keyboard input to it over Bluetooth. "+
        "The phone has no accessibility tree: find targets by looking at the picture. "+
        "Work in a loop: call phoneport_screenshot, choose one visible target, act once, then read the picture the action returns before the next step. "+
        "Coordinates are pixels of the newest full screenshot, with 0,0 at the top left. "+
        "Never repeat an action because its result is unclear: look first. A tool that reports an error may still have sent input, and its result says so. "+
        "Typing needs a text field with a visible cursor. It takes US ASCII and the accented letters and symbols the iPhone's U.S. keyboard types with Option, such as \u00E9, \u00F1, \u00FC, \u00E7, curly quotes, dashes and \u20AC; emoji and other scripts are refused. "+
        "Home sends Command+H, which needs no setup on the iPhone. phoneport_key also presses shortcuts such as cmd+a, cmd+c and cmd+v. "+
        SwipeRule+" "+
        (foreground
            ?"Each input brings the PhonePort window to the front for a moment. If the user is working in another window, Windows refuses and no input is sent: ask the user to click the PhonePort window. "+ForegroundFlick
            :"Input goes to the PhonePort window in the background: the window does not need to be in front, and the PC's pointer and keyboard are not used, so the user can keep working. "+
             "If a result says someone is using the phone, the user touched the PhonePort window moments ago or during your input. The result says how many seconds to wait: wait, take a new screenshot because the screen may have changed, then continue. Ask the user only if it keeps happening. ")+
        "Ask the user before a step that sends a message, pays, deletes something or changes a setting. "+
        "After a tool error, call phoneport_status for the next setup step. Phone pictures can hold private information: keep them in this session.";
    }
    // The same text, with the notification rules at the end when phoneport_notifications is listed.
    internal static string Instructions(bool foreground,bool notifications) {
        return Instructions(foreground)+(notifications?" "+Notifications.Instruction:"");
    }

    readonly int fixedPid,maxSide;
    readonly bool keepFocus,foreground,notifications;
    readonly NotificationSession notificationSession=new NotificationSession();
    // Tests replace these to point the server at a pipe they serve themselves.
    internal Func<int> Resolve;
    // phoneport_notifications picks its receiver among those of this Windows session only.
    internal Func<int> ResolveNotifications;

    // Whether a PhonePort update is waiting, and whether a receiver from this install is open.
    // The self-test replaces them to drive Serve without a package.
    internal Func<bool> UpdatePending;
    internal Func<bool> OwnReceiverRunning;
    // How often an idle Serve wakes to ask whether it should step aside for an update.
    internal int PollMs=500;
    // After the receiver check finds a receiver from this install (or fails), it waits this long
    // before it lists processes again: the update cannot install while that window is open.
    internal int ReceiverRecheckMs=5000;
    // Called by the reader thread for each line after it counts as arriving and before it is
    // queued. The self-test holds a line there; null otherwise.
    internal Action<string> BeforeQueue;
    bool receiverCheckFailed;
    internal const string StepAsideLine="phoneport mcp: a PhonePort update is waiting. This server is idle, so it is closing to let Windows install it. Reconnect the PhonePort server in your agent host if it does not restart by itself.";

    internal McpServer(int pid,bool keep,int side,bool front=false,bool notes=false) {
        fixedPid=pid;keepFocus=keep;maxSide=side;foreground=front;
        notifications=notes || Notifications.ListedByDefault;
        Resolve=()=>Doctor.Select(Receivers(),fixedPid);
        ResolveNotifications=()=>Doctor.Select(Notifications.Receivers(),fixedPid);
        UpdatePending=()=>UpdateWatch.Pending;
        OwnReceiverRunning=UpdateWatch.OwnReceiverRunning;
    }

    // The request being handled, so that a cancellation from the client can end a long wait.
    readonly object requestGate=new object();
    string runningId;
    CancellationTokenSource running;
    readonly List<string> cancelledEarly=new List<string>();
    static string IdKey(object id) { return id is string?"s:"+(string)id:"n:"+Convert.ToString(id,CultureInfo.InvariantCulture); }
    CancellationToken Begin(object id) {
        lock(requestGate) {
            running=new CancellationTokenSource();runningId=IdKey(id);
            if(cancelledEarly.Remove(runningId))running.Cancel();
            return running.Token;
        }
    }
    void End() {
        CancellationTokenSource done;
        lock(requestGate) { done=running;running=null;runningId=null; }
        if(done!=null)done.Dispose();
    }
    internal void CancelRequest(object id) {
        string key=IdKey(id);
        lock(requestGate) {
            if(running!=null && runningId==key) { running.Cancel();return; }
            cancelledEarly.Add(key);
            if(cancelledEarly.Count>32)cancelledEarly.RemoveAt(0);
        }
    }
    // Called for every input line as it arrives, before the line is queued. Returns a problem
    // to log, or null. Only notifications/cancelled is acted on here.
    internal string Watch(string line) {
        if(line.IndexOf("notifications/cancelled",StringComparison.Ordinal)<0)return null;
        try {
            var message=new JavaScriptSerializer().DeserializeObject(line) as Dictionary<string,object>;
            object method,raw,requestId;
            if(message==null || !message.TryGetValue("method",out method) || (method as string)!="notifications/cancelled")return null;
            var p=message.TryGetValue("params",out raw)?raw as Dictionary<string,object>:null;
            if(p==null || !p.TryGetValue("requestId",out requestId) || !ValidId(requestId))return "a cancellation without a valid requestId was ignored";
            CancelRequest(requestId);
            return null;
        }
        catch(Exception e) { return "a cancellation message could not be read ("+e.GetType().Name+")"; }
    }

    // Set while a phoneport_notifications call runs; cancelled when another request is queued,
    // which ends that call's wait early. Guarded by requestGate.
    CancellationTokenSource waitYield;
    // Whether a request (not a notification) waits in the input queue. Set by Serve.
    Func<bool> queuedRequest;
    // A JSON-RPC request line: a valid id and a method. ping says whether Handle would answer
    // it as a plain ping.
    static bool Request(string line,out object id,out bool ping) {
        id=null;ping=false;
        Dictionary<string,object> message;
        try { message=Json.DeserializeObject(line) as Dictionary<string,object>; }
        catch(Exception e) { Log("an input line is not JSON; it is queued for its error reply ("+e.GetType().Name+")");return false; }
        object method,raw;
        if(message==null || !message.TryGetValue("id",out id) || !ValidId(id) || !message.TryGetValue("method",out method) || !(method is string))return false;
        ping=(string)method=="ping" && (!message.TryGetValue("params",out raw) || raw==null || raw is Dictionary<string,object>);
        return true;
    }
    // Called by the reader for every input line. While phoneport_notifications runs, a ping is
    // answered here at once (the reply comes back and the line is not queued), and any other
    // request ends that call's wait early. Otherwise the line is only queued.
    internal string Arrive(string line,Action<string> enqueue) {
        lock(requestGate) {
            object id;bool ping;
            if(waitYield!=null && Request(line,out id,out ping)) {
                if(ping)return Json.Serialize(new Dictionary<string,object>{{"jsonrpc","2.0"},{"id",id},{"result",new Dictionary<string,object>()}});
                waitYield.Cancel();
            }
            enqueue(line);
            return null;
        }
    }
    object CallNotifications(Dictionary<string,object> a,CancellationToken cancel) {
        CancellationToken yield;
        lock(requestGate) {
            waitYield=new CancellationTokenSource();
            if(queuedRequest!=null && queuedRequest())waitYield.Cancel();
            yield=waitYield.Token;
        }
        try { return Notifications.McpCall(ResolveNotifications,a,cancel,yield,notificationSession); }
        finally {
            CancellationTokenSource done;
            lock(requestGate) { done=waitYield;waitYield=null; }
            done.Dispose();
        }
    }
    static int[] Receivers() {
        var found=new List<int>();
        foreach(string name in Receiver.ProcessNames)foreach(var p in Process.GetProcessesByName(name))using(p)found.Add(p.Id);
        return found.ToArray();
    }
    static string Version() { return FileVersionInfo.GetVersionInfo(typeof(McpServer).Assembly.Location).ProductVersion; }
    // Set by the self-test, which provokes refusals on purpose.
    internal static bool Quiet;
    internal static void Log(string message) { if(!Quiet)Console.Error.WriteLine("phoneport mcp: "+message); }

    internal static int Run(string[] args) {
        int pid=0,side=1280;bool keep=false,front=false,notes=false;
        for(int i=1;i<args.Length;i++) {
            // Keeping PhonePort in front only means something for foreground input, so it selects it.
            if(args[i]=="--keep-focus")keep=front=true;
            else if(args[i]=="--foreground")front=true;
            else if(args[i]=="--notifications")notes=true;
            else if(args[i]=="--pid") { if(++i>=args.Length || !Int32.TryParse(args[i],out pid) || pid<1)throw new ArgumentException("Use --mcp --pid PID with one positive receiver PID"); }
            else if(args[i]=="--max-side") { if(++i>=args.Length || !Int32.TryParse(args[i],out side) || side<320 || side>4096)throw new ArgumentException("Use --mcp --max-side N with N from 320 to 4096"); }
            else throw new ArgumentException("Unknown --mcp option: "+args[i]);
        }
        var server=new McpServer(pid,keep,side,front,notes);
        // Standard output carries protocol messages only, one JSON object per line, UTF-8.
        // Anything else this process prints goes to standard error.
        var input=new StreamReader(new InputWatch(Console.OpenStandardInput()),new UTF8Encoding(false));
        var output=new StreamWriter(Console.OpenStandardOutput(),new UTF8Encoding(false));
        output.NewLine="\n";output.AutoFlush=true;
        Console.SetOut(Console.Error);
        Log("server "+Version()+" ready on standard input and output; "+(front?"foreground":"background")+" input"+(server.notifications?"; phoneport_notifications listed":""));
        UpdateWatch.Start();
        return server.Serve(input,output);
    }
    // Reads requests from input and writes one reply line each to output. The self-test runs it
    // on its own streams.
    internal int Serve(TextReader input,TextWriter output) {
        TextWriter errors=Console.Error;
        // A reader thread keeps reading while a request runs, so that notifications/cancelled
        // can end a long phoneport_notifications wait, a ping is answered during that wait, and
        // another request ends the wait early. Requests still run one at a time, in order.
        var lines=new System.Collections.Concurrent.BlockingCollection<string>();
        queuedRequest=()=>lines.ToArray().Any(queued=>{object id;bool ping;return Request(queued,out id,out ping);});
        Exception ended=null;
        // Lines read but not yet queued: a line on its way into the queue counts as waiting.
        int arriving=0;
        // Bytes the reader has taken from the input but not yet turned into queued lines (part of
        // a line, or lines still in the reader's buffer) also count as waiting.
        var reading=input as StreamReader;
        var watch=reading==null?null:reading.BaseStream as InputWatch;
        Func<bool> waiting=()=>lines.Count>0 || Volatile.Read(ref arriving)>0 || (watch!=null && watch.Receiving);
        var reader=new Thread(()=>{
            try {
                for(;;) {
                    string line=input.ReadLine();
                    if(line==null)break;
                    Interlocked.Increment(ref arriving);
                    try {
                        if(BeforeQueue!=null)BeforeQueue(line);
                        string problem=Watch(line);
                        if(problem!=null && !Quiet)errors.WriteLine("phoneport mcp: "+problem);
                        string now=Arrive(line,lines.Add);
                        if(now!=null)lock(output)output.WriteLine(now);
                    }
                    finally { Interlocked.Decrement(ref arriving); }
                }
            }
            catch(Exception e) { ended=e; }
            finally { lines.CompleteAdding(); }
        });
        reader.IsBackground=true;reader.Start();
        // Set while a receiver from this install was seen: the next receiver check waits until
        // receiverNext (Environment.TickCount).
        bool receiverSeen=false;int receiverNext=0;
        for(;;) {
            string line;
            // Wake about twice a second while idle. A line in the queue is taken at once.
            if(!lines.TryTake(out line,PollMs)) {
                if(lines.IsCompleted)break; // the input closed and every line was handled
                // Nothing arrived for a whole interval and nothing runs. Ask about the receiver
                // only while an update is pending.
                if(!UpdatePending())continue;
                // Requests run on this thread, so none runs here; kept as a guard.
                bool busy;lock(requestGate)busy=running!=null;
                if(busy || waiting())continue;
                bool receiver;
                if(receiverSeen && unchecked(Environment.TickCount-receiverNext)<0)receiver=true;
                else {
                    try { receiver=OwnReceiverRunning(); }
                    catch(Exception e) {
                        // Unsure counts as running: stay open. Said once.
                        if(!receiverCheckFailed) { receiverCheckFailed=true;Log("the PhonePort window check failed ("+e.GetType().Name+"); this server stays open"); }
                        receiver=true;
                    }
                    receiverSeen=receiver;
                    if(receiver)receiverNext=unchecked(Environment.TickCount+ReceiverRecheckMs);
                }
                if(!UpdateWatch.ShouldStepAside(true,busy,waiting(),receiver))continue;
                // Every reply has been written. Standard output gets nothing more.
                errors.WriteLine(StepAsideLine);
                // A line that came in while that line was written is served first; the server
                // steps aside at the next idle point instead.
                if(waiting())continue;
                return 0;
            }
            if(line.Trim().Length==0)continue;
            string reply=Handle(line);
            if(reply==null)continue;
            try { lock(output)output.WriteLine(reply); }
            catch(IOException e) { Log("the client closed the connection: "+e.Message);return 0; }
        }
        if(ended is IOException) { Log("the client closed the input stream: "+ended.Message);return 0; }
        if(ended!=null)throw new InvalidOperationException("Reading standard input failed: "+ended.Message,ended);
        return 0;
    }

    static bool ValidId(object value) {
        return value is string || value is int || value is long || value is double || value is decimal;
    }
    static string Error(object id,int code,string message) {
        return Json.Serialize(new Dictionary<string,object>{{"jsonrpc","2.0"},{"id",id},
            {"error",new Dictionary<string,object>{{"code",code},{"message",message}}}});
    }
    // One request line in, one reply line out; null for a notification.
    internal string Handle(string line) {
        object id=null;
        try {
            object parsed;
            try { parsed=Json.DeserializeObject(line); }
            catch(Exception e) { Log("unreadable message: "+e.Message);return Error(null,-32700,"Parse error: "+e.Message); }
            var message=parsed as Dictionary<string,object>;
            if(message==null)return Error(null,-32600,"Send one JSON-RPC request object per line; batches are not supported");
            bool hasId=message.TryGetValue("id",out id);
            if(hasId && !ValidId(id))return Error(null,-32600,"Request id must be a string or number");
            object named;message.TryGetValue("method",out named);
            string method=named as string;
            if(method==null)return hasId && !message.ContainsKey("result") && !message.ContainsKey("error")?Error(id,-32600,"Missing method"):null;
            if(!hasId)return null;
            object raw;
            var parameters=new Dictionary<string,object>();
            if(message.TryGetValue("params",out raw) && raw!=null) {
                parameters=raw as Dictionary<string,object>;
                if(parameters==null)return Error(id,-32600,"params must be an object");
            }
            object result;
            CancellationToken cancel=Begin(id);
            try { result=Dispatch(method,parameters,cancel); }
            finally { End(); }
            if(result==null)return null; // the client cancelled this request: no reply
            return Json.Serialize(new Dictionary<string,object>{{"jsonrpc","2.0"},{"id",id},{"result",result}});
        }
        catch(McpError e) { Log(e.Message);return Error(id,e.Code,e.Message); }
        catch(Exception e) { Log("internal error: "+e);return Error(id,-32603,"Internal error: "+e.Message); }
    }
    object Dispatch(string method,Dictionary<string,object> p,CancellationToken cancel) {
        switch(method) {
            case "initialize":
                object asked;p.TryGetValue("protocolVersion",out asked);
                string version=asked as string;
                return new Dictionary<string,object>{
                    {"protocolVersion",version!=null && Versions.Contains(version)?version:Fallback},
                    {"capabilities",new Dictionary<string,object>{{"tools",new Dictionary<string,object>{{"listChanged",false}}}}},
                    {"serverInfo",new Dictionary<string,object>{{"name","phoneport"},{"title","PhonePort"},{"version",Version()}}},
                    {"instructions",Instructions(foreground,notifications)}};
            case "ping":return new Dictionary<string,object>();
            case "tools/list":return new Dictionary<string,object>{{"tools",Tools(notifications)}};
            case "tools/call":return Call(p,cancel);
            default:throw new McpError(-32601,"Method not found: "+method);
        }
    }

    static Dictionary<string,object> Field(string type,string description) {
        return new Dictionary<string,object>{{"type",type},{"description",description}};
    }
    static Dictionary<string,object> Tool(string name,string title,string description,bool readOnly,Dictionary<string,object> properties,params string[] required) {
        var schema=new Dictionary<string,object>{{"type","object"},{"properties",properties},{"additionalProperties",false}};
        if(required.Length>0)schema["required"]=required;
        // An input tool acts on a real phone, and through it on the outside world.
        var hints=new Dictionary<string,object>{{"title",title},{"readOnlyHint",readOnly},{"destructiveHint",!readOnly},{"idempotentHint",readOnly},{"openWorldHint",!readOnly}};
        return new Dictionary<string,object>{{"name",name},{"title",title},{"description",description},{"inputSchema",schema},{"annotations",hints}};
    }
    internal static List<object> Tools() {
        Func<Dictionary<string,object>> wait=()=>{
            var field=Field("integer","Milliseconds to wait after the input before the returned picture is taken. Default 700. Raise it for a slow screen.");
            field["minimum"]=0;field["maximum"]=5000;return field;
        };
        const string X="pixels from the left edge of the newest full screenshot",Y="pixels from the top edge of the newest full screenshot";
        var format=Field("string","jpeg (default, smaller) or png (exact pixels).");format["enum"]=new[]{"jpeg","png"};
        var key=Field("string","The key to press: "+PhoneKeys.KeyNames+". For a shortcut, join the iPhone's modifier keys (cmd, shift, option, ctrl) and a key with +, for example cmd+a, cmd+shift+z, option+left or shift+right. A letter or digit needs a modifier.");
        var duration=Field("integer","Length of the drag in milliseconds. Default 400. Leave it out with flick: a flick given a duration is sent as a fast drag, not as scrolling.");duration["minimum"]=50;duration["maximum"]=900;
        return new List<object>{
            Tool("phoneport_status","PhonePort status",
                "Report whether PhonePort is running, the iPhone is mirroring and Bluetooth control is ready, with the next setup step when it is not, and the licence state (license: full, trial, trial_ended, no_store_licence or unknown). Sends no input and takes no focus. Call it first, and after any tool error.",
                true,new Dictionary<string,object>()),
            Tool("phoneport_screenshot","iPhone screenshot",
                "Return the mirrored iPhone's current picture. Sends no input and takes no focus. The result gives the picture's width and height; x and y in every other tool are pixels in this full picture, with 0,0 at the top left. "+
                "To read small text, pass x, y, width and height together: that region comes back enlarged, and input coordinates still refer to the full picture. "+
                "A frame_age_ms above 1000 means the screen is still or the stream has stalled.",
                true,new Dictionary<string,object>{{"format",format},
                    {"x",Field("number","Left edge of a region to enlarge, in "+X+".")},{"y",Field("number","Top edge of the region, in "+Y+".")},
                    {"width",Field("number","Width of the region in full-screenshot pixels.")},{"height",Field("number","Height of the region in full-screenshot pixels.")}}),
            Tool("phoneport_tap","Tap the iPhone",
                "Tap one point on the iPhone, then return the picture taken after the wait. Take coordinates from the newest full screenshot. Read the returned picture before the next action, and never repeat a tap because its result is unclear.",
                false,new Dictionary<string,object>{{"x",Field("number","Where to tap: "+X+".")},{"y",Field("number","Where to tap: "+Y+".")},{"wait_ms",wait()}},"x","y"),
            Tool("phoneport_swipe","Drag on the iPhone",
                "Press at one point, drag to another and release, then return the picture. "+SwipeRule+" "+
                "To scroll a list down, flick upward: start low and end higher. A PhonePort receiver older than 1.1.0 sends a flick as a fast drag.",
                false,new Dictionary<string,object>{{"x1",Field("number","Start: "+X+".")},{"y1",Field("number","Start: "+Y+".")},
                    {"x2",Field("number","End: "+X+".")},{"y2",Field("number","End: "+Y+".")},
                    {"duration_ms",duration},{"flick",Field("boolean","true to scroll a list or turn a page; false (default) to press, drag and release.")},{"wait_ms",wait()}},"x1","y1","x2","y2"),
            Tool("phoneport_type","Type on the iPhone",
                "Type text into the text field that has the cursor, then return the picture. Tap the field first and check that a cursor is visible. 1 to 1,024 characters: US ASCII letters, digits, punctuation, tab and newline, plus the accented letters and symbols the iPhone's U.S. keyboard types with Option (\u00E1 \u00E8 \u00EA \u00EB \u00F1 \u00E7 \u00DF \u00F8 \u00E6 \u201C \u201D \u2018 \u2019 \u2013 \u2014 \u2026 \u20AC \u00A3 \u00A9 \u00B0 and others). Emoji and other scripts are refused and nothing is typed. A newline presses Return.",
                false,new Dictionary<string,object>{{"text",Field("string","The text to type.")},{"wait_ms",wait()}},"text"),
            Tool("phoneport_key","Press a key on the iPhone",
                "Press one key or shortcut, then return the picture. With no text field focused, space and enter activate the focused control. cmd+a selects all, cmd+c copies, cmd+v pastes the iPhone's clipboard, cmd+z undoes, option+left and option+right move by word, cmd+space opens Search. "+
                "Shortcuts and the keys escape, delete, pageup and pagedown need PhonePort 1.0.3 or later; an older receiver refuses them and nothing is sent.",
                false,new Dictionary<string,object>{{"key",key},{"wait_ms",wait()}},"key"),
            Tool("phoneport_home","Go to the Home Screen",
                "Go to the iPhone's Home Screen, then return the picture. Sends Command+H, which needs no setup on the iPhone. A PhonePort receiver older than 1.0.3 gets Button 2 instead, which goes Home only after Button 2 is mapped to Home in AssistiveTouch; the result's warning says when that happened.",
                false,new Dictionary<string,object>{{"wait_ms",wait()}}),
            Tool("phoneport_batch","Run several inputs",
                "Run several commands in one call when the sequence is already known, then return the picture. Separate commands with semicolons: tap X Y; swipe X1 Y1 X2 Y2 [ms] (press, drag, release); flick X1 Y1 X2 Y2 (scroll; with ms, a fast drag instead); page left|right (one page sideways); type \"text\"; key NAME; home; wait MS; settle [ms]; changed; hold MS; down X Y; move X Y; up X Y. "+
                "Coordinates are full-screenshot pixels. The batch stops at the first failure and nothing is retried. End a batch before any step that cannot be undone, and look. "+
                "An input needs a picture less than a second old, so after a wait of about a second on a screen that has stopped moving the next command is refused: put that command in a new call.",
                false,new Dictionary<string,object>{{"commands",Field("string","The commands, separated by semicolons. Example: tap 120 640; wait 500; type \"hello\"; key enter")},{"wait_ms",wait()}},"commands")};
    }
    // The eight phone tools, plus phoneport_notifications at the end when it is listed.
    internal static List<object> Tools(bool notifications) {
        var tools=Tools();
        if(notifications)tools.Add(Notifications.Tool());
        return tools;
    }

    static double Number(Dictionary<string,object> a,string name,double low,double high,bool integer=false) {
        object value;
        if(!a.TryGetValue(name,out value) || value==null)throw new ArgumentException("Missing argument: "+name+". Nothing was sent.");
        if(!(value is int || value is long || value is decimal || value is double))throw new ArgumentException(name+" must be a number. Nothing was sent.");
        double n=Convert.ToDouble(value,CultureInfo.InvariantCulture);
        if(Double.IsNaN(n) || Double.IsInfinity(n) || n<low || n>high || (integer && n!=Math.Truncate(n)))
            throw new ArgumentException(name+" must be "+(integer?"an integer ":"")+"from "+low.ToString(CultureInfo.InvariantCulture)+" to "+high.ToString(CultureInfo.InvariantCulture)+". Nothing was sent.");
        return n;
    }
    static bool Given(Dictionary<string,object> a,string name) { object value;return a.TryGetValue(name,out value) && value!=null; }
    static double Optional(Dictionary<string,object> a,string name,double fallback,double low,double high,bool integer=false) { return Given(a,name)?Number(a,name,low,high,integer):fallback; }
    static bool OptionalBool(Dictionary<string,object> a,string name,bool fallback) {
        if(!Given(a,name))return fallback;
        object value=a[name];
        if(!(value is bool))throw new ArgumentException(name+" must be a boolean. Nothing was sent.");
        return (bool)value;
    }
    static string Text(Dictionary<string,object> a,string name) {
        object value;
        if(!a.TryGetValue(name,out value) || !(value is string))throw new ArgumentException("Missing text argument: "+name+". Nothing was sent.");
        return (string)value;
    }

    // The picture an agent sees: the phone image, made smaller when its longer side exceeds the limit.
    internal static Size Shown(int width,int height,int side) {
        double scale=Math.Min(1.0,side/(double)Math.Max(width,height));
        return new Size(Math.Max(1,(int)Math.Round(width*scale)),Math.Max(1,(int)Math.Round(height*scale)));
    }
    // A screenshot pixel to the phone-image pixel under its centre, as a batch word.
    internal static string Native(double value,int shown,int native,string name) {
        if(Double.IsNaN(value) || value<0 || value>=shown)
            throw new ArgumentException(name+" is outside the screenshot (0 to "+(shown-1).ToString(CultureInfo.InvariantCulture)+"). Take a new screenshot and use its pixels. Nothing was sent.");
        double mapped=Math.Max(0,Math.Min(native-1,(value+.5)*native/shown-.5));
        return mapped.ToString("0.###",CultureInfo.InvariantCulture);
    }
    // phoneport_swipe as batch words. A flick goes with four arguments, which the receiver may
    // turn into wheel scrolling, unless the caller gave a duration: that asks for the fast drag.
    internal static string[] SwipeWords(bool flick,bool timed,int duration,string x1,string y1,string x2,string y2) {
        if(flick && !timed)return new[]{"flick",x1,y1,x2,y2};
        return new[]{flick?"flick":"swipe",x1,y1,x2,y2,duration.ToString(CultureInfo.InvariantCulture)};
    }
    // phoneport_batch: input and timing commands only, with coordinates moved to phone pixels.
    internal static List<string[]> MapBatch(string script,Size shown,Size native) {
        if(script.Length>16384)throw new ArgumentException("Command batch is too long");
        var result=new List<string[]>();
        foreach(var tokens in Plan.Tokenize(script)) {
            string name=tokens[0].ToLowerInvariant();
            if(!BatchCommands.Contains(name))
                throw new ArgumentException("phoneport_batch does not run '"+tokens[0]+"'. It accepts: "+String.Join(", ",BatchCommands)+". Use phoneport_screenshot to look. Nothing was sent.");
            var mapped=(string[])tokens.Clone();
            int coordinates=name=="tap" || name=="move" || name=="down" || name=="up"?2:name=="swipe" || name=="flick"?4:0;
            if(mapped.Length<1+coordinates)throw new ArgumentException("Wrong argument count for "+name+". Nothing was sent.");
            for(int i=0;i<coordinates;i++) {
                double value;
                if(!Double.TryParse(mapped[1+i],NumberStyles.Float,CultureInfo.InvariantCulture,out value))throw new ArgumentException("Invalid "+name+" argument "+(i+1)+". Nothing was sent.");
                mapped[1+i]=i%2==0?Native(value,shown.Width,native.Width,name+" x"):Native(value,shown.Height,native.Height,name+" y");
            }
            result.Add(mapped);
        }
        if(result.Count==0)throw new ArgumentException("commands is empty. Nothing was sent.");
        return result;
    }
    static string Encode(Bitmap source,Rectangle region,Size size,bool png,out string mime) {
        using(var output=new Bitmap(size.Width,size.Height,PixelFormat.Format24bppRgb))
        using(var memory=new MemoryStream()) {
            using(var g=Graphics.FromImage(output)) {
                g.InterpolationMode=System.Drawing.Drawing2D.InterpolationMode.HighQualityBicubic;
                g.PixelOffsetMode=System.Drawing.Drawing2D.PixelOffsetMode.HighQuality;
                g.DrawImage(source,new Rectangle(0,0,size.Width,size.Height),region,GraphicsUnit.Pixel);
            }
            if(png) { output.Save(memory,ImageFormat.Png);mime="image/png"; }
            else {
                var codec=ImageCodecInfo.GetImageEncoders().First(c=>c.FormatID==ImageFormat.Jpeg.Guid);
                using(var options=new EncoderParameters(1)) {
                    options.Param[0]=new EncoderParameter(System.Drawing.Imaging.Encoder.Quality,82L);
                    output.Save(memory,codec,options);
                }
                mime="image/jpeg";
            }
            return Convert.ToBase64String(memory.ToArray());
        }
    }
    static List<object> Lines(string text) {
        var result=new List<object>();
        foreach(string line in text.Split(new[]{'\r','\n'},StringSplitOptions.RemoveEmptyEntries)) {
            try { result.Add(Json.DeserializeObject(line)); }
            catch(Exception e) { Log("kept a line that is not JSON as text: "+e.Message);result.Add(line); }
        }
        return result;
    }
    static Dictionary<string,object> Result(bool error,Dictionary<string,object> info,string data,string mime) {
        var content=new List<object>();
        if(data!=null)content.Add(new Dictionary<string,object>{{"type","image"},{"data",data},{"mimeType",mime}});
        content.Add(new Dictionary<string,object>{{"type","text"},{"text",Json.Serialize(info)}});
        var result=new Dictionary<string,object>{{"content",content}};
        if(error)result["isError"]=true;
        return result;
    }
    static Dictionary<string,object> Fail(string error,string next) {
        return Result(true,new Dictionary<string,object>{{"status","error"},{"error",error},{"input_may_have_been_submitted",false},{"next",next}},null,null);
    }
    static long Describe(Dictionary<string,object> info,PhoneFrame frame,Size shown) {
        long age=(long)Frames.GetTickCount64()-Frames.Number(frame.Meta,"received_tick_ms");
        info["width"]=shown.Width;info["height"]=shown.Height;info["frame_age_ms"]=age;
        return age;
    }
    // The setup check words its advice for the command line; say the same for a tool caller.
    static string Next(string code,string next) {
        if(code=="ready")return "Ready. Take a screenshot, act once, then read the picture the action returns.";
        if(code=="idle_image")return "Ready. The screen is still, so the last picture is kept; an input tool wakes the stream before it acts.";
        return next;
    }

    static void AppendWarning(Dictionary<string,object> info,string text) {
        if(String.IsNullOrEmpty(text))return;
        object existing;
        if(info.TryGetValue("warning",out existing) && existing is string && ((string)existing).Length>0)
            info["warning"]=(string)existing+" "+text;
        else info["warning"]=text;
    }

    object Call(Dictionary<string,object> p,CancellationToken cancel) {
        object named;p.TryGetValue("name",out named);
        string name=named as string;
        var tool=Tools(notifications).OfType<Dictionary<string,object>>().FirstOrDefault(t=>(string)t["name"]==name);
        if(name==null || tool==null)throw new McpError(-32602,"Unknown tool: "+name);
        object raw;
        var a=new Dictionary<string,object>();
        if(p.TryGetValue("arguments",out raw) && raw!=null) {
            a=raw as Dictionary<string,object>;
            if(a==null)throw new McpError(-32602,"arguments must be an object");
        }
        // Checks its own arguments; every result carries the untrusted-text preamble first.
        if(name==Notifications.ToolName)return CallNotifications(a,cancel);
        try {
            var schema=(Dictionary<string,object>)tool["inputSchema"];
            var allowed=(Dictionary<string,object>)schema["properties"];
            foreach(string key in a.Keys)
                if(!allowed.ContainsKey(key))throw new ArgumentException("Unknown argument: "+key+". Nothing was sent.");
            if(name=="phoneport_status")return Status();
            if(name=="phoneport_screenshot")return Screenshot(a);
            return Act(name,a);
        }
        catch(ArgumentException e) { Log(name+" refused: "+e.Message);return Fail(e.Message,"Fix the arguments and call again. Nothing was sent to the phone."); }
        catch(Exception e) { Log(name+" failed before any input: "+e.Message);return Fail(e.Message,FailureNext(Licence())); }
    }
    // The next step after a failure that sent nothing: setup advice, unless the trial has ended.
    internal static string FailureNext(LicenseState licence) {
        return "Nothing was sent to the phone. "+(licence.Ended?licence.EndedNext():"Call phoneport_status for the next setup step.");
    }
    // The receiver's licence state, or unknown when no single receiver can be asked.
    LicenseState Licence() {
        try { return Desktop.AskLicense(Resolve()); }
        catch(Exception e) { Log("licence not checked: "+e.Message);return LicenseState.Unknown; }
    }
    object Status() {
        var printed=new StringWriter();TextWriter saved=Console.Out;
        Console.SetOut(printed);
        try { Doctor.Run(fixedPid); } finally { Console.SetOut(saved); }
        var report=Lines(printed.ToString()).OfType<Dictionary<string,object>>().FirstOrDefault();
        if(report==null)throw new InvalidOperationException("The setup check printed no result");
        string code=Convert.ToString(report["code"]);
        bool usable=code=="ready" || code=="idle_image";
        report.Remove("command");
        // Once the trial has ended, --doctor's next already says so; keep it.
        object licence;
        if(!report.TryGetValue("license",out licence) || Convert.ToString(licence)!="trial_ended")report["next"]=Next(code,Convert.ToString(report["next"]));
        report["ready"]=usable;
        report["ready_for_input"]=usable;
        report["server"]="phoneport "+Version();
        if(usable) {
            try {
                using(var frame=Frames.Read(Convert.ToInt32(report["pid"],CultureInfo.InvariantCulture),true)) {
                    Size shown=Shown(frame.Width,frame.Height,maxSide);
                    report["screenshot_width"]=shown.Width;report["screenshot_height"]=shown.Height;
                }
            } catch(Exception e) { Log("status could not read the picture size: "+e.Message); }
        }
        return Result(false,report,null,null);
    }
    object Screenshot(Dictionary<string,object> a) {
        string format=Given(a,"format")?Text(a,"format").ToLowerInvariant():"jpeg";
        if(format!="jpeg" && format!="png")throw new ArgumentException("format is jpeg or png");
        bool crop=new[]{"x","y","width","height"}.Any(name=>Given(a,name));
        double cx=0,cy=0,cw=0,ch=0;
        if(crop) { cx=Number(a,"x",0,4095);cy=Number(a,"y",0,4095);cw=Number(a,"width",1,4096);ch=Number(a,"height",1,4096); }
        int pid=Resolve();
        using(var frame=Frames.Read(pid,true)) {
            Size shown=Shown(frame.Width,frame.Height,maxSide),size=shown;
            var region=new Rectangle(0,0,frame.Width,frame.Height);
            var info=new Dictionary<string,object>{{"status","ok"}};
            long age=Describe(info,frame,shown);
            if(crop) {
                if(cx+cw>shown.Width || cy+ch>shown.Height)throw new ArgumentException("The region is outside the "+shown.Width+" x "+shown.Height+" screenshot");
                double fx=frame.Width/(double)shown.Width,fy=frame.Height/(double)shown.Height;
                int left=(int)Math.Floor(cx*fx),top=(int)Math.Floor(cy*fy);
                int right=Math.Min(frame.Width,(int)Math.Ceiling((cx+cw)*fx)),bottom=Math.Min(frame.Height,(int)Math.Ceiling((cy+ch)*fy));
                region=Rectangle.FromLTRB(left,top,Math.Max(left+1,right),Math.Max(top+1,bottom));
                // Enlarge up to twice the phone's own pixels, within the size limit.
                double zoom=Math.Min(2.0,maxSide/(double)Math.Max(region.Width,region.Height));
                size=new Size(Math.Max(1,(int)Math.Round(region.Width*zoom)),Math.Max(1,(int)Math.Round(region.Height*zoom)));
                info["region"]=new Dictionary<string,object>{{"x",cx},{"y",cy},{"width",cw},{"height",ch}};
                info["note"]="This picture is one enlarged region, for reading. Input coordinates still refer to the full "+shown.Width+" x "+shown.Height+" screenshot.";
            }
            else if(age>1000)info["note"]="The picture is "+age+" ms old: the screen is still, or the stream has stalled. An input tool wakes the stream before it acts.";
            string mime;string data=Encode(frame.Image,region,size,format=="png",out mime);
            return Result(false,info,data,mime);
        }
    }
    string Advice(int pid,string error,bool submitted) {
        // An ended trial keeps mirroring and control off, so no other advice applies.
        var licence=Desktop.AskLicense(pid);
        if(licence.Ended)
            return (submitted?"Part of the input may have reached the phone before it stopped: read the picture first. ":"Nothing was sent. ")+licence.EndedNext();
        if(error.IndexOf("denied focus",StringComparison.OrdinalIgnoreCase)>=0 || error.IndexOf("Focus changed",StringComparison.OrdinalIgnoreCase)>=0)
            return (submitted?"Part of the input may have reached the phone before focus was lost: read the picture first. ":"")+
                "Windows kept another window in front, so input stopped. Ask the user to click the PhonePort window, then act again.";
        if(error.IndexOf("someone is using the phone",StringComparison.OrdinalIgnoreCase)>=0)
            return (submitted?"Part of the input may have reached the phone before it stopped: read the picture first. ":"Nothing was sent. ")+
                "The user is using the PhonePort window, so input stood back. Wait the seconds the error names (a few seconds if it names none), take a new screenshot because the screen may have changed, then continue. "+
                "Ask the user only if this keeps happening. The user sets the wait in PhonePort's menu: Receiver > Agent wait after my input.";
        if(error.IndexOf("is minimized",StringComparison.OrdinalIgnoreCase)>=0 || error.IndexOf("is hidden",StringComparison.OrdinalIgnoreCase)>=0)
            return (submitted?"Part of the input may have reached the phone before it stopped: read the picture first. ":"Nothing was sent. ")+
                "Ask the user to restore the PhonePort window. It can stay behind other windows; it only must not be minimized or hidden.";
        string lead=submitted?"Part of the input may have reached the phone. Read the picture before anything else, and do not repeat the action blindly. ":"Nothing was sent. ";
        try {
            using(var status=Frames.Read(pid,false,true)) {
                var finding=Doctor.Assess(status.Meta,pid,(long)Frames.GetTickCount64());
                return lead+Next(finding.code,finding.next);
            }
        } catch(Exception e) { Log("no receiver status for advice: "+e.Message);return lead+"Call phoneport_status for the next setup step."; }
    }
    object Act(string name,Dictionary<string,object> a) {
        int wait=(int)Optional(a,"wait_ms",700,0,5000,true);
        // Read every argument before the receiver is contacted, so a wrong call sends nothing.
        double[] at=null;string text=null;int duration=0;bool flick=false,timed=false;
        switch(name) {
            case "phoneport_tap":at=new[]{Number(a,"x",0,4095),Number(a,"y",0,4095)};break;
            case "phoneport_swipe":
                at=new[]{Number(a,"x1",0,4095),Number(a,"y1",0,4095),Number(a,"x2",0,4095),Number(a,"y2",0,4095)};
                flick=OptionalBool(a,"flick",false);
                timed=Given(a,"duration_ms");
                duration=(int)Optional(a,"duration_ms",400,50,900,true);break;
            case "phoneport_type":
                text=Text(a,"text").Replace("\r\n","\n").Replace('\r','\n');
                PhoneKeys.CheckText(text," Nothing was typed.");
                break;
            case "phoneport_key":text=Text(a,"key");Plan.Key(text);break;
            case "phoneport_batch":
                // Validate full batch semantics (down/up balance, wait budget, count, keys/text) before contacting the receiver.
                text=Text(a,"commands");new Plan(MapBatch(text,new Size(4096,4096),new Size(4096,4096)));break;
        }
        int pid=Resolve();
        int width,height;long age;byte[] before;
        using(var frame=Frames.Read(pid,true)) {
            width=frame.Width;height=frame.Height;before=Vision.Sample(frame.Image);
            age=(long)Frames.GetTickCount64()-Frames.Number(frame.Meta,"received_tick_ms");
        }
        Size shown=Shown(width,height,maxSide);
        var batch=new List<string[]>();
        switch(name) {
            case "phoneport_tap":batch.Add(new[]{"tap",Native(at[0],shown.Width,width,"x"),Native(at[1],shown.Height,height,"y")});break;
            case "phoneport_swipe":
                batch.Add(SwipeWords(flick,timed,duration,Native(at[0],shown.Width,width,"x1"),Native(at[1],shown.Height,height,"y1"),
                    Native(at[2],shown.Width,width,"x2"),Native(at[3],shown.Height,height,"y2")));break;
            case "phoneport_type":batch.Add(new[]{"type",text});break;
            case "phoneport_key":batch.Add(new[]{"key",text});break;
            case "phoneport_home":batch.Add(new[]{"home"});break;
            case "phoneport_batch":batch.AddRange(MapBatch(text,shown,new Size(width,height)));break;
        }
        var userPlan=new Plan(batch);
        bool injectedWake=false;
        // A still screen sends no frames and input needs a fresh one: move the pointer first.
        if(age>300 && userPlan.Input && batch[0][0].ToLowerInvariant()!="wake") {
            batch.Insert(0,new[]{"wake"});
            injectedWake=true;
        }
        var plan=injectedWake?new Plan(batch,true):userPlan;
        var printed=new StringWriter();var complaints=new StringWriter();int code;
        TextWriter savedOut=Console.Out,savedError=Console.Error;
        long started=(long)Frames.GetTickCount64();
        Console.SetOut(printed);Console.SetError(complaints);
        try { using(var lease=plan.Input?new InputLease(pid):null)code=Program.Execute(pid,plan,new Targets(null),keepFocus,foreground); }
        finally { Console.SetOut(savedOut);Console.SetError(savedError); }
        var problems=Lines(complaints.ToString()).OfType<Dictionary<string,object>>().ToList();
        var info=new Dictionary<string,object>{{"action",name.Substring("phoneport_".Length)},{"steps",Lines(printed.ToString())}};
        foreach(var w in problems.Where(d=>d.ContainsKey("message")))AppendWarning(info,Convert.ToString(w["message"]));
        if(code==1) {
            var problem=problems.FirstOrDefault(d=>d.ContainsKey("error"));
            string error=problem!=null?Convert.ToString(problem["error"]):"The batch stopped";
            object flag;bool submitted=problem!=null && problem.TryGetValue("input_may_have_been_submitted",out flag) && flag is bool && (bool)flag;
            Log(name+" stopped: "+error);
            info["status"]="error";info["error"]=error;info["input_may_have_been_submitted"]=submitted;info["next"]=Advice(pid,error,submitted);
            if(!submitted)return Result(true,info,null,null);
        } else {
            info["status"]=code==2?"submitted_not_settled":code==3?"submitted_cleanup_warning":"submitted";
            info["verify"]="Read the picture. Submitted input is not proof that the phone did it.";
        }
        Thread.Sleep(wait);
        try {
            using(var frame=Frames.Read(pid,true)) {
                Size size=Shown(frame.Width,frame.Height,maxSide);string mime;
                string data=Encode(frame.Image,new Rectangle(0,0,frame.Width,frame.Height),size,false,out mime);
                Describe(info,frame,size);
                int delta=Vision.Difference(before,Vision.Sample(frame.Image));
                info["change_permille"]=delta;info["screen_changed"]=delta>=30;
                if(Frames.Number(frame.Meta,"received_tick_ms")<started)
                    AppendWarning(info,"No new picture arrived after the input. The screen did not change, or the stream has stalled.");
                return Result(code==1 || code==3,info,data,mime);
            }
        } catch(Exception e) {
            Log("no picture after "+name+": "+e.Message);
            info["picture_error"]=e.Message;
            var licence=Desktop.AskLicense(pid);
            info["next"]="Input was sent, but no picture could be read afterwards. Do not repeat the action. "+(licence.Ended?licence.EndedNext():"Call phoneport_status.");
            return Result(true,info,null,null);
        }
    }
}
