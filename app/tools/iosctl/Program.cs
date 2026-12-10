using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;

// The Store package gives iosctl a Start menu entry. Started from there, it gets a console
// window of its own that would close as soon as the help text is printed. Then, and only
// then, it explains itself and waits for Enter. A run from a terminal shares that terminal's
// console with the shell, so more than one process is attached and nothing changes.
static class StartMenuLaunch {
    [System.Runtime.InteropServices.DllImport("kernel32.dll",SetLastError=true)]
    static extern uint GetConsoleProcessList(uint[] processes,uint count);
    internal const string Message=
        "iosctl is PhonePort's command-line helper. Agents and scripts use it to see and control\n"+
        "the iPhone mirrored in PhonePort. It does nothing on its own when opened from Start.\n\n"+
        "Open a terminal (for example Windows Terminal or PowerShell) and run:\n"+
        "  iosctl --help\n\n"+
        "Guide and support: https://graniteai.co/PhonePort/Support\n";
    // Pure rule, covered by the self-test: no arguments, nothing redirected, and this process
    // is the only one attached to its console.
    internal static bool ShouldPause(int argCount,bool inputRedirected,bool outputRedirected,uint consoleProcesses) {
        return argCount==0 && !inputRedirected && !outputRedirected && consoleProcesses==1;
    }
    internal static uint ConsoleProcesses() {
        var list=new uint[8];
        uint count=GetConsoleProcessList(list,(uint)list.Length);
        // 0 means no console or the call failed; either way the caller does not pause.
        return count;
    }
    internal static bool Applies(int argCount) {
        bool inRedirected,outRedirected;
        try{inRedirected=Console.IsInputRedirected;outRedirected=Console.IsOutputRedirected;}
        catch(IOException e){Console.Error.WriteLine("console state unavailable: "+e.Message);return false;}
        return ShouldPause(argCount,inRedirected,outRedirected,argCount==0?ConsoleProcesses():0);
    }
}

sealed class Command {
    internal string Name;
    internal string[] Args;
    internal double N(int i) { return Double.Parse(Args[i],CultureInfo.InvariantCulture); }
}
sealed class Plan {
    internal readonly List<Command> Commands=new List<Command>();
    internal bool Input;
    internal bool Control;
    internal static List<string[]> Tokenize(string text) {
        var result=new List<string[]>();var words=new List<string>();var word=new StringBuilder();char quote='\0';bool started=false;
        for(int i=0;i<=text.Length;i++) {
            char ch=i==text.Length?'\0':text[i];
            if(quote!='\0') {
                if(ch=='\0')throw new ArgumentException("Unclosed command quote");
                if(ch==quote)quote='\0';
                else if(ch=='\\' && i+1<text.Length && (text[i+1]==quote || text[i+1]=='\\')){word.Append(text[i+1]);i++;}
                else word.Append(ch);
                continue;
            }
            if(ch=='\'' || ch=='\"') {quote=ch;started=true;continue;}
            if(ch=='\0' || ch==';' || Char.IsWhiteSpace(ch)) {
                if(started){words.Add(word.ToString());word.Clear();started=false;}
                if(ch=='\0' || ch==';'){if(words.Count>0)result.Add(words.ToArray());words.Clear();}
            } else {word.Append(ch);started=true;}
        }
        return result;
    }
    static void Count(Command c,int low,int high) { if(c.Args.Length<low || c.Args.Length>high)throw new ArgumentException("Wrong argument count for "+c.Name); }
    static double Range(Command c,int i,double low,double high,bool integer=false) {
        double n;
        if(!Double.TryParse(c.Args[i],NumberStyles.Float,CultureInfo.InvariantCulture,out n) || Double.IsNaN(n) || Double.IsInfinity(n) || n<low || n>high || (integer && n!=Math.Truncate(n)))throw new ArgumentException("Invalid "+c.Name+" argument "+(i+1));
        return n;
    }
    internal static PhoneKeys.Press Key(string name) { return PhoneKeys.Parse(name); }
    static List<string[]> Bounded(string script) {
        if(script.Length>16384)throw new ArgumentException("Command batch is too long");
        return Tokenize(script);
    }
    internal Plan(string script):this(Bounded(script),false) {}
    // Commands already split into words. The MCP server builds its batches this way, so
    // text to type needs no quoting. Every rule below applies to both entry points.
    internal Plan(IEnumerable<string[]> batch,bool injectedWake=false) {
        bool held=false;int heldWait=0,totalWait=0;
        foreach(var tokens in batch) {
            if(tokens==null || tokens.Length==0)throw new ArgumentException("Empty command");
            var c=new Command{Name=tokens[0].ToLowerInvariant(),Args=tokens.Skip(1).ToArray()};
            if(held && c.Name!="move" && c.Name!="up" && c.Name!="wait")throw new ArgumentException("While holding, use only move, a short wait, and up");
            bool action=false;
            switch(c.Name) {
                case "tap":case "move":case "down":case "up":
                    Count(c,2,2);Range(c,0,0,4095);Range(c,1,0,4095);action=true;break;
                case "swipe":case "flick":
                    Count(c,4,5);for(int i=0;i<4;i++)Range(c,i,0,4095);if(c.Args.Length==5)Range(c,4,50,900,true);action=true;break;
                case "home":case "wake":Count(c,0,0);action=true;break;
                case "page":Count(c,1,1);if(c.Args[0]!="left" && c.Args[0]!="right")throw new ArgumentException("page expects left or right");action=true;break;
                case "go":Count(c,1,1);action=true;break;
                case "type":
                    Count(c,1,1);c.Args[0]=c.Args[0].Replace("\r\n","\n").Replace('\r','\n');
                    PhoneKeys.CheckText(c.Args[0],"");
                    action=true;break;
                case "key":Count(c,1,1);Key(c.Args[0]);action=true;break;
                case "hold":Count(c,1,1);Range(c,0,0,350,true);break;
                case "wait":
                    Count(c,1,1);int ms=(int)Range(c,0,0,5000,true);totalWait+=ms;if(held)heldWait+=ms;
                    if(heldWait>1000 || totalWait>15000)throw new ArgumentException("Wait budget exceeded");break;
                case "settle":Count(c,0,1);if(c.Args.Length>0)Range(c,0,100,5000,true);break;
                case "snapshot":case "shot":
                    Count(c,1,2);if(c.Args.Length==2)Range(c,1,.1,2);ValidatePath(c.Args[0]);break;
                case "crop":
                    Count(c,5,6);ValidatePath(c.Args[0]);Range(c,1,0,4095,true);Range(c,2,0,4095,true);Range(c,3,1,4096,true);Range(c,4,1,4096,true);if(c.Args.Length==6)Range(c,5,.1,4);break;
                case "grid":Count(c,0,1);if(c.Args.Length>0)Range(c,0,0,255,true);break;
                case "status":case "preflight":case "targets":case "changed":Count(c,0,0);break;
                case "tapv":case "gov":throw new ArgumentException("Automatic retries were removed. Use tap/go, then observe the result.");
                default:throw new ArgumentException("Unknown command: "+c.Name);
            }
            if(c.Name=="down") {if(held)throw new ArgumentException("Nested down");held=true;heldWait=0;}
            else if(c.Name=="up") {if(!held)throw new ArgumentException("up requires down in the same batch");held=false;}
            else if(held && action && c.Name!="move")throw new ArgumentException("Release the held button before another action");
            Input|=action;Control|=action || c.Name=="preflight";Commands.Add(c);
        }
        if(held)throw new ArgumentException("down must have a matching up in the same batch");
        int maxCommands=injectedWake && Commands.Count>0 && Commands[0].Name=="wake"?65:64;
        if(Commands.Count==0 || Commands.Count>maxCommands)throw new ArgumentException("Use 1-64 commands per batch");
        if(Commands.Skip(1).Any(c=>c.Name=="wake"))throw new ArgumentException("wake must be the first command in a batch");
        if(Commands.Any(c=>c.Name=="snapshot") && Commands.Count!=1)throw new ArgumentException("snapshot is a standalone observation; never mix retained images with input or verification");
    }
    static void ValidatePath(string path) {
        if(!String.Equals(Path.GetExtension(path),".png",StringComparison.OrdinalIgnoreCase))throw new ArgumentException("Capture paths must end in .png");
        Path.GetFullPath(path);
    }
}

sealed class Targets {
    internal int Width,Height;
    internal readonly Dictionary<string,double[]> Values=new Dictionary<string,double[]>(StringComparer.OrdinalIgnoreCase);
    internal Targets(string path) {
        if(path==null)return;
        if(new FileInfo(path).Length>65536)throw new ArgumentException("Target map is too large");
        var map=Frames.Json.Deserialize<Dictionary<string,object>>(File.ReadAllText(path));
        if(map==null)throw new ArgumentException("Invalid target map JSON");
        Width=(int)Frames.Number(map,"width");Height=(int)Frames.Number(map,"height");
        if(Width<1 || Height<1 || Width>4096 || Height>4096)throw new ArgumentException("Invalid target-map dimensions");
        object rawTargets;
        if(!map.TryGetValue("targets",out rawTargets))throw new ArgumentException("Target map is missing targets");
        var values=rawTargets as Dictionary<string,object>;
        if(values==null)throw new ArgumentException("targets must be an object");
        if(values.Count>256)throw new ArgumentException("Too many targets");
        foreach(var entry in values) {
            if(!System.Text.RegularExpressions.Regex.IsMatch(entry.Key,"^[a-zA-Z0-9_-]{1,64}$"))throw new ArgumentException("Invalid target name");
            var xy=entry.Value as System.Collections.IList;
            if(xy==null || xy.Count!=2)throw new ArgumentException("Targets require x,y");
            foreach(object value in xy)if(!(value is int || value is long || value is double || value is decimal))throw new ArgumentException("Target coordinates must be numbers");
            double x=Convert.ToDouble(xy[0],CultureInfo.InvariantCulture),y=Convert.ToDouble(xy[1],CultureInfo.InvariantCulture);
            Desktop.Map(new Rectangle(0,0,Width,Height),Width,Height,x,y);Values.Add(entry.Key,new[]{x,y});
        }
    }
    internal double[] Get(string name,PhoneFrame frame) {
        if(frame.Width!=Width || frame.Height!=Height)throw new ArgumentException("Target map belongs to different phone dimensions");
        double[] xy;if(!Values.TryGetValue(name,out xy))throw new ArgumentException("Unknown target: "+name);
        return xy;
    }
}

static class Program {
    internal static void Output(object value) { Console.WriteLine(Frames.Json.Serialize(value)); }
    static PhoneFrame Read(int pid,FrameSession session,bool control) {
        var frame=Frames.Read(pid);try{session.Check(frame,control);return frame;}catch{frame.Dispose();throw;}
    }
    static void Idle(int pid,FrameSession session,int timeoutMs=3500) {
        long after=(long)Frames.GetTickCount64(),previous=0;
        Thread.Sleep(180);var timer=Stopwatch.StartNew();int quiet=0;
        while(timer.ElapsedMilliseconds<timeoutMs) {
            using(var probe=Frames.Read(pid,false,true)) {
                if(!Frames.Flag(probe.Meta,"mirror_active") || Frames.Flag(probe.Meta,"mirror_paused"))
                    throw new InvalidDataException("Mirroring stopped or paused while waiting for input to finish");
                session.Check(probe,true);
                long tick=Frames.Number(probe.Meta,"control_tick_ms");
                if(Frames.Drained(probe.Meta,after)) {if(tick!=previous)quiet++;}else quiet=0;
                previous=tick;
                if(quiet==2)return;
            }
            Thread.Sleep(100);
        }
        throw new TimeoutException("Receiver input is still busy; outcome unknown, do not replay");
    }
    static void Geometry(Plan plan,Targets targets,PhoneFrame frame) {
        var r=new Rectangle(0,0,frame.Width,frame.Height);
        foreach(var c in plan.Commands) {
            switch(c.Name) {
                case "tap":case "move":case "down":case "up":Desktop.Map(r,frame.Width,frame.Height,c.N(0),c.N(1));break;
                case "swipe":case "flick":Desktop.Map(r,frame.Width,frame.Height,c.N(0),c.N(1));Desktop.Map(r,frame.Width,frame.Height,c.N(2),c.N(3));break;
                case "go":targets.Get(c.Args[0],frame);break;
                case "crop":if(c.N(1)+c.N(3)>frame.Width || c.N(2)+c.N(4)>frame.Height)throw new ArgumentException("Crop exceeds phone dimensions");break;
            }
        }
    }
    // A batch's error line. A batch with status carries the licence facts too, and the
    // trial-ended next: a locked receiver has no picture, so status fails there.
    internal static Dictionary<string,object> ErrorResult(string error,bool submitted,LicenseState licence) {
        var result=new Dictionary<string,object>{{"status","error"},{"error",error},{"input_may_have_been_submitted",submitted},{"replayed",false}};
        return licence==null?result:licence.Apply(result);
    }
    internal static int Execute(int pid,Plan plan,Targets targets,bool keep,bool foreground=false) {
        var session=new FrameSession();Desktop desktop=null;byte[] baseline=null;int hold=-1; // -1: per-gesture default (flick 40 ms, page 300 ms)
        var total=Stopwatch.StartNew();
        // Asked before any frame is read, so status reports it from a locked receiver too.
        LicenseState licence=plan.Commands.Any(c=>c.Name=="status")?Desktop.AskLicense(pid):null;
        try {
            if(plan.Commands[0].Name=="snapshot") {
                var c=plan.Commands[0];
                using(var frame=Frames.Read(pid,true)) {
                    frame.Meta["frame_age_ms"]=(long)Frames.GetTickCount64()-Frames.Number(frame.Meta,"received_tick_ms");
                    frame.Meta["frame_fresh"]=Frames.Number(frame.Meta,"frame_age_ms")<=1000;
                    frame.Meta["purpose"]="inspection_only";
                    Vision.Save(frame,c.Args[0],c.Args.Length==2?c.N(1):1,new Rectangle(0,0,frame.Width,frame.Height));
                    Output(new{command=c.Name,status="saved",path=Path.GetFullPath(c.Args[0]),frame_age_ms=Frames.Number(frame.Meta,"frame_age_ms"),frame_fresh=Frames.Flag(frame.Meta,"frame_fresh"),purpose="inspection_only"});
                }
                return 0;
            }
            if(plan.Commands[0].Name=="wake") {
                long before;
                using(var idle=Frames.Read(pid,true)) {
                    session.Check(idle,true);
                    Geometry(plan,targets,idle);
                    if(Frames.Flag(idle.Meta,"control_busy"))throw new InvalidOperationException("Receiver is processing input; observe before starting another batch");
                    before=Frames.Number(idle.Meta,"received_tick_ms");
                    desktop=new Desktop(pid,keep,foreground);desktop.Prepare(idle);desktop.Wake();
                }
                // A new frame separates a static screen from a stalled stream.
                // Require two consecutive idle probes: wake's second move can still be queued
                // after the first, and the batch would then be refused as busy.
                var waited=Stopwatch.StartNew();bool awake=false;int idleProbes=0;
                while(!awake && waited.ElapsedMilliseconds<1500) {
                    using(var probe=Frames.Read(pid,false,true)) {
                        if(!Frames.Flag(probe.Meta,"mirror_active") || Frames.Flag(probe.Meta,"mirror_paused"))
                            throw new InvalidDataException("Mirroring stopped or paused while waking the stream");
                        session.Check(probe,true);
                        idleProbes=Frames.Number(probe.Meta,"received_tick_ms")>before && !Frames.Flag(probe.Meta,"control_busy")?idleProbes+1:0;
                    }
                    awake=idleProbes>=2;
                    if(!awake)Thread.Sleep(30);
                }
                if(!awake) {
                    // Moves reach the phone only while control is on; say which layer failed.
                    bool controlOn;using(var check=Frames.Read(pid,false,true))controlOn=Frames.Flag(check.Meta,"control_focused");
                    throw new TimeoutException(controlOn?"No new frame after moving the pointer; the mirror may be stalled. No press was sent."
                        :foreground?"Phone control is off, so the pointer did not move. Click the mirrored phone (or begin the batch with a tap) to turn it on. No press was sent."
                        :"Phone control did not stay on in PhonePort, so the pointer did not move. Ensure the PhonePort window is not minimized and Bluetooth control is ready. No press was sent.");
                }
                Output(new{command="wake",status="awake",waited_ms=waited.ElapsedMilliseconds,button_pressed=false});
            }
            using(var first=Read(pid,session,plan.Control)) {
                Geometry(plan,targets,first);
                if(plan.Input && Frames.Flag(first.Meta,"control_busy"))throw new InvalidOperationException("Receiver is processing input; observe before starting another batch");
            }
            if(plan.Input && desktop==null)desktop=new Desktop(pid,keep,foreground);
            foreach(var c in plan.Commands) {
                if(c.Name=="wake")continue;
                if(total.ElapsedMilliseconds>120000)throw new TimeoutException("Batch exceeded two minutes");
                if(c.Name=="wait"){Thread.Sleep((int)c.N(0));Output(new{command=c.Name,status="elapsed"});continue;}
                if(desktop!=null && desktop.Holding && (c.Name=="move" || c.Name=="up")) {
                    // A gesture uses one observed geometry. Do not block on a
                    // new frame while holding a button; release before capture.
                    if(c.Name=="move")desktop.Move(c.N(0),c.N(1));else desktop.Up(c.N(0),c.N(1));
                    Output(new{command=c.Name,status="submitted",physical_result="verify_by_observation"});
                    if(c.Name=="up")Idle(pid,session);
                    continue;
                }
                if(c.Name=="hold"){hold=(int)c.N(0);continue;}
                if(c.Name=="targets"){Output(new{command=c.Name,width=targets.Width,height=targets.Height,targets=targets.Values});continue;}
                if(c.Name=="settle") {
                    if(baseline==null)throw new InvalidOperationException("No comparable baseline; perform one input before settle");
                    var timer=Stopwatch.StartNew();byte[] prior=null;bool changed=false;int stable=0,cap=c.Args.Length==0?2500:(int)c.N(0);
                    while(timer.ElapsedMilliseconds<cap) {
                        using(var f=Read(pid,session,plan.Control)) {
                            var sample=Vision.Sample(f.Image);
                            changed|=Vision.Difference(baseline,sample)>=30;
                            if(changed && prior!=null && Vision.Difference(prior,sample)<=2)stable++;else stable=0;
                            prior=sample;
                        }
                        if(stable>=2)break;Thread.Sleep(100);
                    }
                    Output(new{command=c.Name,status=stable>=2?"settled":changed?"unstable":"unchanged",elapsed_ms=timer.ElapsedMilliseconds,semantic_success="not_checked"});
                    if(stable<2)return 2;baseline=prior;continue;
                }
                int idleTimeout=3500;
                using(var frame=Read(pid,session,plan.Control)) {
                    switch(c.Name) {
                        case "status":Output(licence.Apply(frame.Meta));continue;
                        case "preflight":
                            for(int i=0;i<2;i++){Thread.Sleep(150);using(var probe=Read(pid,session,true)){}}
                            Output(new{command=c.Name,status="ready",pid=pid,width=frame.Width,height=frame.Height,physical_input="not_tested"});continue;
                        case "shot":Vision.Save(frame,c.Args[0],c.Args.Length==2?c.N(1):1,new Rectangle(0,0,frame.Width,frame.Height));Output(new{command=c.Name,status="saved",path=Path.GetFullPath(c.Args[0])});continue;
                        case "crop":Vision.Save(frame,c.Args[0],c.Args.Length==6?c.N(5):2,new Rectangle((int)c.N(1),(int)c.N(2),(int)c.N(3),(int)c.N(4)));Output(new{command=c.Name,status="saved",path=Path.GetFullPath(c.Args[0])});continue;
                        case "grid":Output(Vision.Grid(frame.Image,c.Args.Length==1?(int)c.N(0):45));continue;
                        case "changed":
                            var sample=Vision.Sample(frame.Image);int delta=Vision.Difference(baseline,sample);baseline=sample;
                            Output(new{command=c.Name,permille=delta,changed=delta>=30,semantic_success="not_checked"});continue;
                    }
                    baseline=Vision.Sample(frame.Image);desktop.Prepare(frame);
                    string sent=null;int notches=0; // flick and page: "wheel" with the notch count, or "drag"
                    switch(c.Name) {
                        case "tap":desktop.Tap(c.N(0),c.N(1));break;
                        case "go":var point=targets.Get(c.Args[0],frame);desktop.Tap(point[0],point[1]);break;
                        case "home":
                            bool chord=desktop.Home(frame.Width/2.0,frame.Height/2.0);
                            Output(new{command=c.Name,status="submitted",sent=chord?"command+h":"button2",physical_result="verify_by_observation"});
                            if(!chord)Console.Error.WriteLine(Frames.Json.Serialize(new{status="warning",message="This PhonePort is older than 1.0.3, so Home went as Button 2, which goes Home only when it is mapped to Home in AssistiveTouch"}));
                            Idle(pid,session);continue;
                        case "move":desktop.Move(c.N(0),c.N(1));break;
                        case "down":desktop.Down(c.N(0),c.N(1));break;
                        case "up":desktop.Up(c.N(0),c.N(1));break;
                        case "swipe":desktop.Swipe(c.N(0),c.N(1),c.N(2),c.N(3),c.Args.Length==5?(int)c.N(4):400,40,false);break;
                        case "flick":
                            // Four arguments may go as wheel notches; a duration asks for the fast drag.
                            notches=desktop.Flick(c.N(0),c.N(1),c.N(2),c.N(3),c.Args.Length==4,c.Args.Length==5?(int)c.N(4):180,hold<0?40:hold); // a longer still press on a list row reads as a tap
                            sent=notches>0?"wheel":"drag";
                            if(notches>0)idleTimeout=Math.Max(idleTimeout,Desktop.WheelIdleMs(notches));break;
                        case "page":
                            notches=desktop.Page(c.Args[0]=="right",hold<0?300:hold); // Home Screen paging by drag needs the dwell
                            sent=notches>0?"wheel":"drag";
                            if(notches>0)idleTimeout=Math.Max(idleTimeout,Desktop.WheelIdleMs(notches));break;
                        case "type":
                            idleTimeout=Math.Max(3500,PhoneKeys.StrokeEstimate(c.Args[0])*340+2000);
                            desktop.Type(c.Args[0]);break;
                        case "key":desktop.PressOrShortcut(Plan.Key(c.Args[0]));break;
                    }
                    if(sent==null)Output(new{command=c.Name,status="submitted",physical_result="verify_by_observation"});
                    else if(notches>0)Output(new{command=c.Name,status="submitted",sent=sent,notches=notches,physical_result="verify_by_observation"});
                    else Output(new{command=c.Name,status="submitted",sent=sent,physical_result="verify_by_observation"});
                }
                if(c.Name!="down")Idle(pid,session,idleTimeout);
            }
            if(desktop!=null) {
                var completed=desktop;desktop=null;completed.Dispose();
                if(completed.RestoreWarning!=null) { Console.Error.WriteLine(Frames.Json.Serialize(new{status="warning",message=completed.RestoreWarning}));return 3; }
            }
            return 0;
        } catch(Exception e) {
            bool mayHaveSubmitted=desktop!=null && desktop.Submitted;
            Console.Error.WriteLine(Frames.Json.Serialize(ErrorResult(e.Message,mayHaveSubmitted,licence)));return 1;
        } finally {
            if(desktop!=null){desktop.Dispose();if(desktop.RestoreWarning!=null)Console.Error.WriteLine(Frames.Json.Serialize(new{status="warning",message=desktop.RestoreWarning}));}
        }
    }
    static void ConfigureUtf8Console() {
        var utf8=new System.Text.UTF8Encoding(false);
        try { Console.OutputEncoding=utf8; }
        catch(IOException) {
            // GUI hosts (including MCP hosts on Windows) spawn iosctl with DETACHED_PROCESS
            // and redirected stdio pipes; SetConsoleOutputCP throws IOException without a console.
            try {
                var writer=new StreamWriter(Console.OpenStandardOutput(),utf8){AutoFlush=true};
                Console.SetOut(writer);
            } catch(IOException) {}
            try {
                var err=new StreamWriter(Console.OpenStandardError(),utf8){AutoFlush=true};
                Console.SetError(err);
            } catch(IOException) {}
        }
    }
    static int Main(string[] args) {
        try {
            // Results name characters outside ASCII (a refused "П"); the console code page would print "?".
            ConfigureUtf8Console();
            if(args.Length==1 && args[0]=="--self-test")return Tests.Run();
            if(args.Length>=1 && args[0]=="--doctor") {
                int selected=0;
                if(args.Length!=1 && (args.Length!=3 || args[1]!="--pid" || !Int32.TryParse(args[2],out selected) || selected<1))throw new ArgumentException("Use --doctor [--pid PID]");
                return Doctor.Run(selected);
            }
            if(args.Length>=1 && args[0]=="--mcp")return McpServer.Run(args);
            if(args.Length>=1 && args[0]=="--notifications")return Notifications.Run(args);
            if(args.Length==1 && args[0]=="--version"){Console.WriteLine("iosctl "+FileVersionInfo.GetVersionInfo(typeof(Program).Assembly.Location).ProductVersion);return 0;}
            if(args.Length==0 && StartMenuLaunch.Applies(0)) {
                Console.Write(StartMenuLaunch.Message+"\nPress Enter to close.");
                Console.ReadLine();
                return 0;
            }
            if(args.Length==0 || (args.Length==1 && args[0]=="--help")) {
                Console.WriteLine("iosctl --pid PID [--targets FILE] [--foreground [--keep-focus]] \"commands\"\nRead README.md for input permissions and examples.\nInput goes to the PhonePort window in the background: the window need not be in front,\nand the PC's pointer and keyboard are not used. --foreground sends real mouse and keyboard\nevents instead, with PhonePort brought to the front.\nCommands: status, preflight, shot PATH [scale], crop PATH X Y W H [zoom],\ngrid [threshold], tap X Y, go NAME, home, type 'text', key NAME,\nswipe X1 Y1 X2 Y2 [ms] (press, drag, release),\nflick X1 Y1 X2 Y2 (scroll; with [ms], a fast drag), page left|right, hold MS,\ndown X Y; move X Y; up X Y, wait MS, changed, settle [ms], targets.\nwake (first in a batch) moves the pointer without pressing so a still screen sends frames.\nsnapshot PATH [scale] saves a retained image for inspection only; run alone.\nQuotes preserve spaces and semicolons. No automatic retries.\n--doctor [--pid PID] diagnoses setup without input (exit 2: action needed).\n--list lists receiver processes; --self-test sends no input.\n--mcp [--pid PID] [--foreground [--keep-focus]] [--max-side N] serves the phone to an agent host as\nModel Context Protocol tools over standard input and output.\n--notifications [--pid PID] [--after C --instance I [--wait MS]] [--limit N] [--app S]\nprints the iPhone's notifications when PhonePort shares them (exit 2: off or not active).\nTake the cursor and instance for --after and --instance from the last result.\n--mcp --notifications also offers them to an agent host as the phoneport_notifications tool.");return 0;
            }
            if(args.Length==1 && args[0]=="--list") {
                foreach(string name in Receiver.ProcessNames)foreach(var p in Process.GetProcessesByName(name))using(p){
                    string listed=null; // an elevated receiver denies MainModule; list it without a path
                    try{listed=p.MainModule.FileName;}
                    catch(System.ComponentModel.Win32Exception e){Console.Error.WriteLine("pid "+p.Id+": path unavailable ("+e.Message+")");}
                    catch(InvalidOperationException e){Console.Error.WriteLine("pid "+p.Id+": path unavailable ("+e.Message+")");}
                    Output(new{pid=p.Id,path=listed});
                }
                return 0;
            }
            int pid=0;string path=null;bool keep=false,foreground=false;int at=0;
            while(at<args.Length && args[at].StartsWith("--",StringComparison.Ordinal)) {
                string option=args[at++];
                // Keeping PhonePort in front only means something for foreground input, so it selects it.
                if(option=="--keep-focus"){keep=true;foreground=true;continue;}
                if(option=="--foreground"){foreground=true;continue;}
                if(at==args.Length)throw new ArgumentException("Missing option value");
                if(option=="--pid"){if(pid!=0 || !Int32.TryParse(args[at++],out pid) || pid<1)throw new ArgumentException("Use one positive receiver PID");}
                else if(option=="--targets"){if(path!=null)throw new ArgumentException("Use one target map");path=args[at++];}
                else throw new ArgumentException("Unknown option: "+option);
            }
            if(pid<1 || at!=args.Length-1)throw new ArgumentException("Use --pid PID followed by one quoted command batch");
            var plan=new Plan(args[at]);var targets=new Targets(path);
            foreach(var c in plan.Commands)if(c.Name=="go" && !targets.Values.ContainsKey(c.Args[0]))throw new ArgumentException("Unknown target: "+c.Args[0]);
            using(var lease=plan.Input?new InputLease(pid):null)return Execute(pid,plan,targets,keep,foreground);
        } catch(Exception e) {Console.Error.WriteLine(Frames.Json.Serialize(new{status="error",error=e.Message,replayed=false}));return 1;}
    }
}
