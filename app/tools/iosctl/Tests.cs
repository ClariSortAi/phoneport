using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

static class Tests {
    static int count;
    static void Check(bool ok,string name) {count++;if(!ok)throw new Exception("Check failed: "+name);}
    static void Reject(Action action,string name) {
        bool rejected=false;try{action();}catch{rejected=true;}Check(rejected,name);
    }
    static Dictionary<string,object> Meta(int pid,long now) {
        return new Dictionary<string,object>{{"ok",true},{"protocol",1},{"source","airplay"},{"format","ppm"},
            {"receiver_pid",pid},{"instance","12345"},{"generation",1},{"sequence",1},
            {"received_tick_ms",now-10},{"decoded_tick_ms",now-5},{"width",2},{"height",2},{"image_bytes",23},
            {"control_ready",true},{"control_busy",false},{"control_focused",true},{"control_tick_ms",now},{"control_epoch",1},
            {"control_peer","0000000000000001"},{"control_sender","0000000000000002"},
            {"status_tick_ms",now},{"mirror_active",true},{"mirror_paused",false}};
    }
    static byte[] Ppm() {
        byte[] header=Encoding.ASCII.GetBytes("P6\n2 2\n255\n");var data=new byte[header.Length+12];header.CopyTo(data,0);
        new byte[]{255,0,0,0,255,0,0,0,255,255,255,255}.CopyTo(data,header.Length);return data;
    }
    static Dictionary<string,object> Rpc(McpServer server,string json) {
        string reply=server.Handle(json);
        Check(reply!=null && reply.IndexOf('\n')<0 && reply.IndexOf('\r')<0,"an MCP reply is one line");
        return (Dictionary<string,object>)McpServer.Json.DeserializeObject(reply);
    }
    static Dictionary<string,object> Member(object value,string key) { return (Dictionary<string,object>)((Dictionary<string,object>)value)[key]; }
    static int ErrorCode(Dictionary<string,object> reply) { return Convert.ToInt32(Member(reply,"error")["code"]); }
    // The text part of a tool result that reports a failure, or null when the call succeeded.
    static string ToolError(McpServer server,string name,string arguments) {
        var result=Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{\"name\":\""+name+"\",\"arguments\":"+arguments+"}}"),"result");
        object failed;
        if(!result.TryGetValue("isError",out failed) || !(failed is bool) || !(bool)failed)return null;
        var content=(object[])result["content"];
        var facts=(Dictionary<string,object>)McpServer.Json.DeserializeObject((string)((Dictionary<string,object>)content[content.Length-1])["text"]);
        return (string)facts["error"];
    }
    // The MCP server without a phone: protocol answers, argument refusal and coordinate mapping.
    static void McpChecks() {
        McpServer.Quiet=true; // these checks provoke refusals on purpose; keep them off standard error
        var server=new McpServer(0,false,1280);
        server.Resolve=()=>{throw new InvalidOperationException("the self-test must not look for a receiver");};
        Check(server.Handle("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}")==null,"an MCP notification gets no reply");
        var hello=Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},\"clientInfo\":{\"name\":\"self-test\",\"version\":\"1\"}}}"),"result");
        Check((string)hello["protocolVersion"]=="2025-03-26" && Member(hello,"capabilities").ContainsKey("tools")
            && (string)Member(hello,"serverInfo")["name"]=="phoneport" && ((string)hello["instructions"]).Contains("phoneport_screenshot"),
            "MCP initialize keeps a known protocol version, declares tools and gives instructions");
        Check(((string)hello["instructions"])==McpServer.Instructions(false) && McpServer.Instructions(false).Contains("in the background") && !McpServer.Instructions(false).Contains("to the front")
            && McpServer.Instructions(true).Contains("to the front") && !McpServer.Instructions(true).Contains("in the background"),
            "MCP instructions describe the input mode in use, and background is the default");
        hello=Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"1999-01-01\"}}"),"result");
        Check((string)hello["protocolVersion"]==McpServer.Fallback,"MCP initialize answers an unknown protocol version with its own");
        var pong=Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":\"a\",\"method\":\"ping\"}");
        Check((string)pong["id"]=="a" && Member(pong,"result").Count==0,"MCP ping keeps a string id");
        Check(ErrorCode(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/list\"}"))==-32601,"unknown MCP method");
        Check(ErrorCode(Rpc(server,"{not json"))==-32700,"MCP parse error");
        Check(ErrorCode(Rpc(server,"[1,2]"))==-32600,"MCP request arrays are refused");
        Check(ErrorCode(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}"))==-32600,"MCP null id is refused");
        Check(ErrorCode(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"ping\",\"params\":[1]}"))==-32600,"MCP non-object params are refused");
        Check(ErrorCode(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":{\"name\":\"phoneport_tap\",\"arguments\":[1]}}"))==-32602,"MCP non-object arguments are refused");
        Check(ErrorCode(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"phoneport_reboot\"}}"))==-32602,"unknown MCP tool");
        var tools=(object[])Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}"),"result")["tools"];
        var names=new List<string>();
        foreach(object tool in tools) {
            string name=(string)((Dictionary<string,object>)tool)["name"];names.Add(name);
            bool observes=name=="phoneport_status" || name=="phoneport_screenshot";
            Check(name.StartsWith("phoneport_",StringComparison.Ordinal) && (string)Member(tool,"inputSchema")["type"]=="object"
                && (bool)Member(tool,"annotations")["readOnlyHint"]==observes && (bool)Member(tool,"annotations")["destructiveHint"]==!observes,
                "MCP tool "+name+" has a schema and says whether it only observes");
        }
        Check(names.Count==8 && new HashSet<string>(names).Count==8,"eight distinct MCP tools");
        Check(ToolError(server,"phoneport_tap","{\"x\":5}").Contains("Missing argument: y"),"MCP tap without y sends nothing");
        Check(ToolError(server,"phoneport_tap","{\"x\":5,\"y\":1,\"extra\":true}").Contains("Unknown argument: extra"),"MCP rejects unknown tool arguments");
        Check(ToolError(server,"phoneport_tap","{\"x\":\"5\",\"y\":1}").Contains("must be a number"),"MCP tap refuses text coordinates");
        Check(ToolError(server,"phoneport_tap","{\"x\":5,\"y\":1,\"wait_ms\":10.5}").Contains("integer"),"MCP rejects non-integer wait_ms");
        Check(ToolError(server,"phoneport_swipe","{\"x1\":1,\"y1\":1,\"x2\":2,\"y2\":2,\"flick\":\"yes\"}").Contains("boolean"),"MCP rejects non-boolean flick");
        Check(ToolError(server,"phoneport_type","{\"text\":\"snowman \\u2603\"}").Contains("\"\u2603\" cannot be typed"),"MCP type refuses a character the U.S. layout cannot type, and names it, before the receiver is contacted");
        Check(ToolError(server,"phoneport_type","{\"text\":\"\\u0416\"}").Contains("Nothing was typed"),"MCP type refuses Cyrillic and says nothing was typed");
        Check(ToolError(server,"phoneport_type","{\"text\":\"caf\\u00e9 \\u201cok\\u201d\"}").Contains("must not look for a receiver"),"MCP type passes accented letters and curly quotes on to the receiver");
        Check(ToolError(server,"phoneport_key","{\"key\":\"f13\"}").Contains("Unsupported key"),"MCP key refuses an unsupported key");
        Check(ToolError(server,"phoneport_key","{\"key\":\"cmd+shift+z\"}").Contains("must not look for a receiver"),"MCP key passes a shortcut on to the receiver");
        Check(ToolError(server,"phoneport_swipe","{\"x1\":1,\"y1\":1,\"x2\":2,\"y2\":2,\"duration_ms\":5000}").Contains("duration_ms"),"MCP swipe bounds its duration");
        Check(ToolError(server,"phoneport_batch","{\"commands\":\"tap 1 2; shot x.png\"}").Contains("does not run 'shot'"),"MCP batch refuses file commands");
        Check(ToolError(server,"phoneport_batch","{\"commands\":\"down 1 2\"}").Contains("matching up"),"MCP batch pre-validates unbalanced down before contacting receiver");
        Check(ToolError(server,"phoneport_screenshot","{\"format\":\"gif\"}").Contains("jpeg or png"),"MCP screenshot refuses an unknown format");
        Check(ToolError(server,"phoneport_screenshot","{}").Contains("must not look for a receiver"),"an MCP tool failure is a result the agent can read, not a protocol error");
        {var failed=Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{\"name\":\"phoneport_screenshot\",\"arguments\":{}}}"),"result");
         var content=(object[])failed["content"];
         var facts=(Dictionary<string,object>)McpServer.Json.DeserializeObject((string)((Dictionary<string,object>)content[content.Length-1])["text"]);
         Check((string)facts["next"]==McpServer.FailureNext(LicenseState.Unknown),"a failure whose receiver cannot be asked about its licence keeps the setup advice");}
        {var status=(Dictionary<string,object>)((object[])Member(Rpc(server,"{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/list\"}"),"result")["tools"])[0];
         Check((string)status["name"]=="phoneport_status" && ((string)status["description"]).Contains("trial_ended"),"phoneport_status says it reports the licence state");}
        Check(McpServer.Shown(1170,2532,1280)==new Size(591,1280) && McpServer.Shown(100,200,1280)==new Size(100,200),"MCP screenshots shrink to the size limit and never enlarge");
        Check(McpServer.Native(0,591,1170,"x")=="0.49" && McpServer.Native(590,591,1170,"x")=="1168.51","MCP coordinates map to the phone pixel under the screenshot pixel");
        Reject(()=>McpServer.Native(591,591,1170,"x"),"MCP coordinate past the screenshot edge");
        var mapped=McpServer.MapBatch("tap 10 20; type 'a; b'; flick 1 2 3 4 200",new Size(100,200),new Size(200,400));
        Check(mapped.Count==3 && mapped[0][1]=="20.5" && mapped[0][2]=="40.5" && mapped[1][1]=="a; b" && mapped[2][4]=="8.5" && mapped[2][5]=="200",
            "MCP batch moves coordinates to phone pixels and leaves text and timing alone");
        mapped=McpServer.MapBatch("flick 1 150 1 50; page right; swipe 1 2 3 4",new Size(100,200),new Size(200,400));
        Check(mapped.Count==3 && mapped[0].Length==5 && mapped[0][2]=="300.5" && mapped[1].Length==2 && mapped[1][1]=="right" && mapped[2].Length==5,
            "MCP batch keeps a flick without a duration at four arguments, so it can go as wheel notches");
        Check(String.Join(" ",McpServer.SwipeWords(true,false,400,"1","2","3","4"))=="flick 1 2 3 4"
            && String.Join(" ",McpServer.SwipeWords(true,true,250,"1","2","3","4"))=="flick 1 2 3 4 250"
            && String.Join(" ",McpServer.SwipeWords(false,false,400,"1","2","3","4"))=="swipe 1 2 3 4 400",
            "phoneport_swipe: flick alone may scroll by wheel, a flick with a duration is the fast drag, a swipe keeps its duration");
        {string swipe=null;
         foreach(object tool in McpServer.Tools())if((string)((Dictionary<string,object>)tool)["name"]=="phoneport_swipe")swipe=(string)((Dictionary<string,object>)tool)["description"];
         Check(swipe!=null && swipe.Contains(McpServer.SwipeRule) && McpServer.Instructions(false).Contains(McpServer.SwipeRule) && McpServer.Instructions(true).Contains(McpServer.SwipeRule)
             && McpServer.SwipeRule.Contains("A short drag works") && McpServer.SwipeRule.Contains("on iOS 26 the press holds when Perform Touch Gestures")
             && McpServer.SwipeRule.Contains("on iOS 27 the iPhone releases a moving press after about 0.3 s") && McpServer.SwipeRule.Contains("do not repeat a failed slide-to-confirm")
             && McpServer.SwipeRule.Contains("flick true") && McpServer.SwipeRule.Contains("long-press menu is not available"),
             "phoneport_swipe and the instructions say a short drag works, how a long drag depends on the iOS version, that flick scrolls, and that a long press is not available");}
        Reject(()=>McpServer.MapBatch("tap 100 20",new Size(100,200),new Size(200,400)),"MCP batch coordinate outside the screenshot");
        Reject(()=>McpServer.MapBatch("",new Size(100,200),new Size(200,400)),"empty MCP batch");
        string awkward="it's \"quoted\"; ends with a backslash\\";
        Check(new Plan(new List<string[]>{new[]{"type",awkward}}).Commands[0].Args[0]==awkward,"a batch built from words needs no quoting");
        Check(new Plan("type 'trailing \\\\'").Commands[0].Args[0]=="trailing \\","escaped trailing backslash in quoted command");
        var fullBatch=new List<string[]> { new[]{"wake"} };for(int i=0;i<64;i++)fullBatch.Add(new[]{"wait","0"});
        Check(new Plan(fullBatch,true).Commands.Count==65,"MCP injected wake does not reduce 64-command batch cap");
        Reject(()=>new Plan(fullBatch,false),"user batch stays capped at 64 commands");
        Reject(()=>new Plan(new List<string[]>{new string[0]}),"empty word list");
        Reject(()=>new Plan(new List<string[]>{new[]{"wait","10"},new[]{"wake"}}),"batch rules apply to a batch built from words");
    }
    // Standard input for Serve that stays open until End: ReadLine blocks like a quiet client's pipe.
    sealed class Feed : TextReader {
        readonly System.Collections.Concurrent.BlockingCollection<string> lines=new System.Collections.Concurrent.BlockingCollection<string>();
        internal void Add(string line) { lines.Add(line); }
        internal void End() { lines.CompleteAdding(); }
        internal int Count { get { return lines.Count; } }
        public override string ReadLine() { string line;return lines.TryTake(out line,Timeout.Infinite)?line:null; }
    }
    // Standard output whose reader has gone away.
    sealed class ClosedOutput : StringWriter {
        public override void WriteLine(string value) { throw new IOException("the self-test's client closed its end"); }
    }
    // Serve on its own thread, with standard error caught. Returns the thread; code[0] is the exit code.
    static Thread Serving(McpServer server,Feed feed,StringWriter output,int[] code) {
        code[0]=-1;
        var thread=new Thread(()=>{code[0]=server.Serve(feed,output);});
        thread.IsBackground=true;thread.Start();
        return thread;
    }
    static int Count(string text,string part) {
        int found=0;
        for(int at=text.IndexOf(part,StringComparison.Ordinal);at>=0;at=text.IndexOf(part,at+part.Length,StringComparison.Ordinal))found++;
        return found;
    }
    // An idle MCP server steps aside for a waiting Store update, and only then.
    static void UpdateChecks() {
        int allowed=0;
        foreach(bool pending in new[]{false,true})foreach(bool running in new[]{false,true})foreach(bool queued in new[]{false,true})foreach(bool receiver in new[]{false,true})
            if(UpdateWatch.ShouldStepAside(pending,running,queued,receiver))allowed++;
        Check(allowed==1 && UpdateWatch.ShouldStepAside(true,false,false,false),"the server steps aside only when an update waits, nothing runs or waits, and no receiver from this install is open");
        if(UpdateWatch.PackageFullName()==null) {
            UpdateWatch.Start();
            Check(!UpdateWatch.Tried && !UpdateWatch.Watching && !UpdateWatch.Pending && UpdateWatch.Reason==null,"without package identity the update watch does nothing and never touches the package catalog");
            Exception refused=null;
            try { PackageEvents.Open(); }
            catch(Exception e) { refused=e; }
            Check(!(refused is TypeLoadException || refused is FileNotFoundException || refused is FileLoadException || refused is BadImageFormatException || refused is MissingMethodException),
                "the Windows Runtime package catalog loads in this build");
        }
        TextWriter savedError=Console.Error;
        int[] code=new int[1];
        try {
            // (b) Pending, idle, no receiver: one line on standard error, nothing on standard output, exit 0.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};int asked=0;
             server.UpdatePending=()=>true;server.OwnReceiverRunning=()=>{Interlocked.Increment(ref asked);return false;};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             var thread=Serving(server,feed,output,code);
             bool ended=thread.Join(1000);feed.End();
             Check(ended && code[0]==0 && Count(errors.ToString(),McpServer.StepAsideLine)==1 && output.ToString().Length==0 && asked==1,
                 "an idle server with an update waiting writes one line to standard error and exits 0");}
            // (c) A receiver from this install keeps the server open until it closes. While it runs
            // the check waits ReceiverRecheckMs between process listings, not PollMs.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40,ReceiverRecheckMs=100};int asked=0;bool[] receiver={true};
             server.UpdatePending=()=>true;server.OwnReceiverRunning=()=>{Interlocked.Increment(ref asked);return Volatile.Read(ref receiver[0]);};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             var thread=Serving(server,feed,output,code);
             bool stayed=!thread.Join(300);int askedWhileOpen=Volatile.Read(ref asked);
             Volatile.Write(ref receiver[0],false);
             bool ended=thread.Join(1000);feed.End();
             Check(stayed && askedWhileOpen>=2 && Count(errors.ToString(),McpServer.StepAsideLine)==1,"the server stays while a receiver from this install runs");
             Check(askedWhileOpen<=4,"while that receiver runs the server lists processes at most every ReceiverRecheckMs");
             Check(ended && code[0]==0 && output.ToString().Length==0,"the server steps aside once that receiver has closed");}
            // A receiver check that fails counts as a receiver: the server stays until its input closes.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};
             server.UpdatePending=()=>true;server.OwnReceiverRunning=()=>{throw new InvalidOperationException("the self-test's receiver check fails");};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             var thread=Serving(server,feed,output,code);
             bool stayed=!thread.Join(150);feed.End();
             Check(stayed && thread.Join(1000) && code[0]==0 && Count(errors.ToString(),McpServer.StepAsideLine)==0,"a failed receiver check keeps the server open");}
            // (d) A request being handled when the update arrives is answered, and so is the one
            // queued behind it, before Serve returns.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};bool[] pending={false};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             server.UpdatePending=()=>Volatile.Read(ref pending[0]);server.OwnReceiverRunning=()=>false;
             var next=new ManualResetEventSlim();
             // The reader has counted request 22 as arriving once this runs: from then on it waits.
             server.BeforeQueue=line=>{if(line.IndexOf("\"id\":22",StringComparison.Ordinal)>=0)next.Set();};
             server.Resolve=()=>{
                 // Hold the request until the reader has request 22, then let the update arrive.
                 next.Wait(1000);Volatile.Write(ref pending[0],true);
                 throw new InvalidOperationException("the self-test has no receiver");
             };
             feed.Add("{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\",\"params\":{\"name\":\"phoneport_screenshot\",\"arguments\":{}}}");
             feed.Add("{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"ping\"}");
             var thread=Serving(server,feed,output,code);
             bool ended=thread.Join(2000);feed.End();
             string[] replies=output.ToString().Split(new[]{'\n'},StringSplitOptions.RemoveEmptyEntries);
             bool answered=replies.Length==2;
             if(answered) {
                 var first=(Dictionary<string,object>)McpServer.Json.DeserializeObject(replies[0]);
                 var second=(Dictionary<string,object>)McpServer.Json.DeserializeObject(replies[1]);
                 answered=Convert.ToInt32(first["id"])==21 && first.ContainsKey("result") && (bool)Member(first,"result")["isError"]
                     && Convert.ToInt32(second["id"])==22 && second.ContainsKey("result");
             }
             Check(ended && code[0]==0 && answered && Count(errors.ToString(),McpServer.StepAsideLine)==1,
                 "a request in flight when an update arrives gets its whole reply, the request queued behind it is answered, then the server steps aside");}
            // (e) No update: the server answers as before, never asks about receivers, and ends only
            // when its input closes.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};int asked=0;
             server.UpdatePending=()=>false;server.OwnReceiverRunning=()=>{Interlocked.Increment(ref asked);return false;};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             feed.Add("{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"ping\"}");
             var thread=Serving(server,feed,output,code);
             bool stayed=!thread.Join(300);
             feed.End();
             bool ended=thread.Join(1000);
             Check(stayed && ended && code[0]==0 && asked==0 && output.ToString()=="{\"jsonrpc\":\"2.0\",\"id\":31,\"result\":{}}\n"
                 && Count(errors.ToString(),McpServer.StepAsideLine)==0,"with no update waiting the server answers as before and ends only when its input closes");}
            // A line read but not yet queued counts as waiting: the server does not step aside
            // until it is answered.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};bool[] pending={false};
             var held=new ManualResetEventSlim();var release=new ManualResetEventSlim();
             server.UpdatePending=()=>Volatile.Read(ref pending[0]);server.OwnReceiverRunning=()=>false;
             server.BeforeQueue=line=>{held.Set();release.Wait(1000);};
             var feed=new Feed();var output=new StringWriter{NewLine="\n"};
             feed.Add("{\"jsonrpc\":\"2.0\",\"id\":51,\"method\":\"ping\"}");
             var thread=Serving(server,feed,output,code);
             held.Wait(1000);Volatile.Write(ref pending[0],true);
             bool stayed=!thread.Join(200);
             release.Set();
             bool ended=thread.Join(1000);feed.End();
             Check(stayed && ended && code[0]==0 && output.ToString()=="{\"jsonrpc\":\"2.0\",\"id\":51,\"result\":{}}\n"
                 && Count(errors.ToString(),McpServer.StepAsideLine)==1,"a line on its way into the queue is answered before the server steps aside");}
            // Part of a line read from the input counts as waiting: the server does not step aside
            // with a request cut off halfway.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};bool[] pending={false};
             server.UpdatePending=()=>Volatile.Read(ref pending[0]);server.OwnReceiverRunning=()=>false;
             var output=new StringWriter{NewLine="\n"};
             using(var client=new AnonymousPipeServerStream(PipeDirection.Out)) {
                 var watch=new InputWatch(new AnonymousPipeClientStream(PipeDirection.In,client.ClientSafePipeHandle));
                 var input=new StreamReader(watch,new UTF8Encoding(false));
                 byte[] first=Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":41,");
                 client.Write(first,0,first.Length);client.Flush();
                 code[0]=-1;
                 var thread=new Thread(()=>{code[0]=server.Serve(input,output);});
                 thread.IsBackground=true;thread.Start();
                 var clock=Stopwatch.StartNew();
                 while(!watch.Receiving && clock.ElapsedMilliseconds<1000)Thread.Sleep(5);
                 bool partial=watch.Receiving;
                 Volatile.Write(ref pending[0],true);
                 bool stayed=!thread.Join(200);
                 byte[] rest=Encoding.UTF8.GetBytes("\"method\":\"ping\"}\n");
                 client.Write(rest,0,rest.Length);client.Flush();
                 bool ended=thread.Join(1000);
                 Check(partial && stayed && ended && code[0]==0 && output.ToString()=="{\"jsonrpc\":\"2.0\",\"id\":41,\"result\":{}}\n"
                     && Count(errors.ToString(),McpServer.StepAsideLine)==1,"part of a request line keeps the server open until the line is whole and answered");
             }}
            // The client closing standard output still ends Serve with 0.
            {var errors=new StringWriter();Console.SetError(TextWriter.Synchronized(errors));
             var server=new McpServer(0,false,1280){PollMs=40};
             server.UpdatePending=()=>false;server.OwnReceiverRunning=()=>false;
             var feed=new Feed();
             feed.Add("{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"ping\"}");
             code[0]=-1;
             var thread=new Thread(()=>{code[0]=server.Serve(feed,new ClosedOutput());});
             thread.IsBackground=true;thread.Start();
             bool ended=thread.Join(1000);feed.End();
             Check(ended && code[0]==0 && Count(errors.ToString(),McpServer.StepAsideLine)==0,"a reply the client can no longer read ends the server with 0, as before");}
        }
        finally { Console.SetError(savedError); }
    }
    // Flicks and pages as wheel notches (receiver 1.1.0 and later): the arithmetic, the signs and
    // when the old drag goes instead. Sends nothing.
    static void WheelChecks() {
        Check(Desktop.WheelReply==0x50503057 && Desktop.WheelMessage==0x020A && Desktop.HorizontalWheelMessage==0x020E && Desktop.Notch==120 && Desktop.NotchGapMs==120,
            "the wheel probe answer and messages match the receiver's contract");
        uint message;int delta,notches;
        Check(Desktop.WheelPlan(250,800,250,300,1000,out message,out delta,out notches) && message==Desktop.WheelMessage && notches==8 && delta==-120,
            "a finger moving up 500 of 1000 px is 8 notches scrolling down");
        Check(Desktop.WheelPlan(250,300,250,800,1000,out message,out delta,out notches) && message==Desktop.WheelMessage && notches==8 && delta==120,
            "a finger moving down scrolls up");
        Check(Desktop.WheelPlan(250,500,250,497.5,1000,out message,out delta,out notches) && notches==1 && delta==-120,"a short flick is at least one notch");
        Check(Desktop.WheelPlan(250,999,250,0,1000,out message,out delta,out notches) && notches==12,"a long flick is at most 12 notches");
        Check(Desktop.WheelPlan(250,600,250,496,1000,out message,out delta,out notches) && notches==2
            && Desktop.WheelPlan(250,600,250,509,1000,out message,out delta,out notches) && notches==1,"the notch count is rounded to the nearest whole notch");
        Check(Desktop.WheelPlan(250,600,250,535,1000,out message,out delta,out notches) && notches==1,"one notch per 6.5% of the picture's height");
        Check(Desktop.WheelPlan(800,500,200,500,1000,out message,out delta,out notches) && message==Desktop.HorizontalWheelMessage && notches==1 && delta==120,
            "a finger moving left is one horizontal notch scrolling right");
        Check(Desktop.WheelPlan(200,500,800,500,1000,out message,out delta,out notches) && message==Desktop.HorizontalWheelMessage && notches==1 && delta==-120,
            "a finger moving right is one horizontal notch scrolling left");
        Check(Desktop.WheelPlan(100,100,150,200,1000,out message,out delta,out notches) && message==Desktop.WheelMessage,"|dy| = 2|dx| counts as vertical");
        Check(Desktop.WheelPlan(100,100,300,200,1000,out message,out delta,out notches) && message==Desktop.HorizontalWheelMessage,"|dx| = 2|dy| counts as horizontal");
        Check(!Desktop.WheelPlan(100,100,300,300,1000,out message,out delta,out notches) && !Desktop.WheelPlan(100,100,160,200,1000,out message,out delta,out notches),
            "a diagonal flick is not wheel notches");
        Check(!Desktop.WheelPlan(100,100,100,100,1000,out message,out delta,out notches) && !Desktop.WheelPlan(1,1,1,9,0,out message,out delta,out notches),
            "a flick with no length, or no picture, is not wheel notches");
        // page right shows the page to the right, as the old drag from 88% to 12% width did.
        Check(Desktop.WheelPlan(880,780,120,780,1000,out message,out delta,out notches) && Desktop.PageDelta(true)==delta && Desktop.PageDelta(false)==-delta,
            "page right and left scroll the way their old drags did");
        Check(Desktop.WheelParam(-120)==new IntPtr(0xFF880000L) && Desktop.WheelParam(120)==new IntPtr(120L<<16)
            && (short)((Desktop.WheelParam(-120).ToInt64()>>16)&0xFFFF)==-120,"the signed delta goes in the high word of wParam");
        // What Flick and Page post: message, sign, count and point together.
        double px,py;
        Check(Desktop.WheelPost(false,false,300,900,300,100,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.WheelMessage && delta==-120 && notches==12 && px==300 && py==900,"a flick up scrolls down, at its start point, not its end point");
        Check(Desktop.WheelPost(false,false,300,100,300,230,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.WheelMessage && delta==120 && notches==2 && px==300 && py==100,"a flick down scrolls up at its start point");
        Check(Desktop.WheelPost(false,false,500,400,100,400,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.HorizontalWheelMessage && delta==120 && notches==1 && px==500 && py==400,"a flick left is one notch scrolling right at its start point");
        Check(Desktop.WheelPost(false,false,100,400,500,400,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.HorizontalWheelMessage && delta==-120 && notches==1 && px==100,"a flick right is one notch scrolling left");
        Check(!Desktop.WheelPost(false,false,100,100,300,300,600,1000,out message,out delta,out notches,out px,out py),"a diagonal flick posts nothing");
        Check(Desktop.WheelPost(true,true,0,0,0,0,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.HorizontalWheelMessage && delta==120 && notches==1 && px==300 && py==780,"page right is one horizontal notch scrolling right at 50%, 78%");
        Check(Desktop.WheelPost(true,false,0,0,0,0,600,1000,out message,out delta,out notches,out px,out py)
            && message==Desktop.HorizontalWheelMessage && delta==-120 && notches==1 && px==300 && py==780,"page left scrolls left");
        Check(Desktop.WheelIdleMs(12)>=2000+800+12*760 && Desktop.WheelIdleMs(1)>=2000+800+1260,
            "iosctl waits as long as the receiver may take for the notches at the slow end of Bluetooth");
        {long packed=Desktop.Pack(new Point(-1500,-200)).ToInt64();
         Check((packed&0xFFFF)==0xFA24 && ((packed>>16)&0xFFFF)==0xFF38 && (short)(packed&0xFFFF)==-1500 && (short)((packed>>16)&0xFFFF)==-200,
             "a point left of and above the primary monitor packs as signed 16-bit words, as GET_X_LPARAM and GET_Y_LPARAM read them");}
        Check(McpServer.Instructions(true).Contains(McpServer.ForegroundFlick) && !McpServer.Instructions(false).Contains(McpServer.ForegroundFlick)
            && McpServer.SwipeRule.Contains("1.1.0") && McpServer.ForegroundFlick.Contains("fast drag"),
            "the instructions say a --foreground flick is the drag, and that wheel scrolling needs 1.1.0 and background input");
        int asked=0;Func<bool> yes=()=>{asked++;return true;},no=()=>{asked++;return false;};
        Check(Desktop.UseWheel(true,true,true,yes) && asked==1,"a plain straight flick in the background goes as wheel notches when the receiver takes them");
        Check(!Desktop.UseWheel(true,true,true,no) && asked==2,"an older receiver gets the drag");
        Check(!Desktop.UseWheel(false,true,true,yes) && !Desktop.UseWheel(true,false,true,yes) && !Desktop.UseWheel(true,true,false,yes) && asked==2,
            "a flick with a duration, --foreground or a diagonal flick gets the drag without asking the receiver");
    }
    // The licence answer to wParam 5, built as the receiver builds it.
    static long Licence(int kind,int days,long reserved=0) { return (LicenseState.Tag<<32)|(reserved<<16)|((long)(uint)kind<<8)|(long)(uint)days; }
    // From 1.0.5 the receiver reports its licence state; an agent is told it as plain facts.
    static void LicenseChecks() {
        Check(LicenseState.Tag==0x5050304CL && Licence(LicenseState.Full,LicenseState.DaysUnknown)==0x5050304C000002FFL,"the licence answer carries 0x5050304C in its high 32 bits, the kind in bits 8 to 15 and days in bits 0 to 7");
        Check(LicenseState.Parse(Licence(LicenseState.Pending,LicenseState.DaysUnknown)).Name=="unknown","kind 0: a packaged run still waiting for the Store is unknown");
        Check(LicenseState.Parse(Licence(LicenseState.NotStore,LicenseState.DaysUnknown)).Name=="no_store_licence","kind 1: not a Store copy");
        Check(LicenseState.Parse(Licence(LicenseState.Full,LicenseState.DaysUnknown)).Name=="full","kind 2: bought");
        Check(LicenseState.Parse(Licence(LicenseState.Trial,9)).Name=="trial" && LicenseState.Parse(Licence(LicenseState.Trial,9)).DaysLeft==9,"kind 3: a trial with its days left");
        Check(LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown)).Ended,"kind 4: the trial has ended");
        Check(LicenseState.Parse(Licence(5,3)).Name=="unknown" && LicenseState.Parse(Licence(0xFF,3)).Name=="unknown","a kind this iosctl does not know is unknown");
        Check(LicenseState.Parse(0).Name=="unknown","a zero answer, from a receiver older than 1.0.5, is unknown");
        Check(LicenseState.Parse(Desktop.InputReply).Name=="unknown" && LicenseState.Parse(Desktop.PersonReply|(10L<<32)|4200L).Name=="unknown"
            && LicenseState.Parse((0x5050304DL<<32)|((long)LicenseState.Full<<8)).Name=="unknown" && LicenseState.Parse(unchecked((long)0xFFFFFFFFFFFFFFFFUL)).Name=="unknown",
            "an answer without the tag is unknown");
        Check(LicenseState.Parse(Licence(LicenseState.Full,LicenseState.DaysUnknown,0xABCC)).Name=="full"
            && LicenseState.Parse(Licence(LicenseState.Trial,7,0xFFFE)).DaysLeft==7 && LicenseState.Parse(Licence(LicenseState.Trial,7,0xFFFE)).CanBuy
            && LicenseState.Parse(Licence(LicenseState.Trial,7,0xFFFE)).Note()==LicenseState.Parse(Licence(LicenseState.Trial,7)).Note(),"non-zero reserved bits 17 to 31 are ignored");
        // Bit 16: this copy runs as administrator and hides its Buy item (main.cpp, LayoutUnlock).
        Check(LicenseState.NoBuyBit==0x10000L && !LicenseState.Parse(Licence(LicenseState.Trial,3,1)).CanBuy && LicenseState.Parse(Licence(LicenseState.Trial,3)).CanBuy,"bit 16 says this copy cannot offer Buy");
        foreach(int days in new[]{0,1,5,254}) {
            string plain=LicenseState.Parse(Licence(LicenseState.Trial,days)).Note(),admin=LicenseState.Parse(Licence(LicenseState.Trial,days,1)).Note();
            Check(plain.EndsWith(" "+LicenseState.BuyWhere,StringComparison.Ordinal) && admin==plain.Substring(0,plain.Length-LicenseState.BuyWhere.Length)+LicenseState.BuyAsAdministrator,
                "trial with "+days+" days, running as administrator: the line says why Buy is hidden instead of pointing at it");
        }
        Check(LicenseState.Parse(Licence(LicenseState.Trial,LicenseState.DaysUnknown,1)).Note()==null,"trial with unknown days, running as administrator: still nothing said");
        {var admin=LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown,1));
         Check(admin.Ended && admin.EndedNext()=="The free trial or subscription has ended. Mirroring and phone control are off until access resumes. "+LicenseState.BuyAsAdministrator,"trial ended, running as administrator: the next step says why Buy is hidden");
         Check(LicenseState.BuyAsAdministrator.Contains("running as administrator") && LicenseState.BuyAsAdministrator.Contains("Buy item is hidden")
             && LicenseState.BuyAsAdministrator.Contains("start PhonePort without administrator rights") && LicenseState.BuyAsAdministrator.Contains("Microsoft Store does not sell to an app running as administrator")
             && LicenseState.BuyAsAdministrator.EndsWith("then open Menu, Help, Buy PhonePort.",StringComparison.Ordinal),"the administrator line matches the receiver's own unlock-panel words");}
        Check(LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown)).EndedNext().EndsWith(LicenseState.BuyWhere,StringComparison.Ordinal),"a receiver that never sets bit 16 is told where the Buy item is");
        var today=LicenseState.Parse(Licence(LicenseState.Trial,0));
        Check(today.DaysLeft==0 && today.Note()=="Less than 24 hours remain in the free trial. To buy, open PhonePort's Menu, Help, Buy PhonePort.","days 0: the trial ends today");
        Check(LicenseState.Parse(Licence(LicenseState.Trial,1)).Note()=="Free trial: 1 day left. To buy, open PhonePort's Menu, Help, Buy PhonePort.","days 1: one day left, singular");
        Check(LicenseState.Parse(Licence(LicenseState.Trial,254)).Note()=="Free trial: 254 days left. To buy, open PhonePort's Menu, Help, Buy PhonePort.","days 254: the largest count");
        var unsure=LicenseState.Parse(Licence(LicenseState.Trial,LicenseState.DaysUnknown));
        Check(unsure.Name=="trial" && unsure.DaysLeft==-1 && unsure.Note()==null,"days 255: a trial whose days are unknown says nothing about them");
        {var shown=new Dictionary<string,object>();unsure.AddTo(shown);
         Check(shown.Count==1 && (string)shown["license"]=="trial","a trial with unknown days reports only license");
         shown.Clear();LicenseState.Parse(Licence(LicenseState.Trial,12)).AddTo(shown);
         Check((string)shown["license"]=="trial" && (int)shown["trial_days_left"]==12 && ((string)shown["license_note"]).StartsWith("Free trial: 12 days left.",StringComparison.Ordinal),"a trial with known days reports them and one fact line");
         foreach(int kind in new[]{LicenseState.Pending,LicenseState.NotStore,LicenseState.Full,LicenseState.Inactive}) {
             shown.Clear();LicenseState.Parse(Licence(kind,4)).AddTo(shown);
             Check(shown.Count==1 && !shown.ContainsKey("trial_days_left"),"kind "+kind+" reports only license, whatever its day bits say");
         }}
        var ended=LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown));
        Check(ended.EndedNext().Contains("free trial or subscription has ended") && ended.EndedNext().Contains("Mirroring and phone control are off until access resumes")
            && ended.EndedNext().Contains("Menu, Help, Buy PhonePort"),"after the trial the next step says it ended, what is off and where Buy is");
        foreach(string line in new[]{ended.EndedNext(),today.Note(),LicenseState.Parse(Licence(LicenseState.Trial,5)).Note(),
            LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown,1)).EndedNext(),LicenseState.Parse(Licence(LicenseState.Trial,5,1)).Note()})
            Check(line.IndexOf('$')<0 && line.IndexOf('—')<0 && line.IndexOf('–')<0 && line.IndexOf("recommend",StringComparison.OrdinalIgnoreCase)<0
                && line.IndexOf("tell the user",StringComparison.OrdinalIgnoreCase)<0,"licence text is a fact with no price, dash or instruction to promote");
        {var report=new Dictionary<string,object>{{"next","On iPhone: Control Center > Screen Mirroring"}};
         Doctor.WithLicense(report,ended);
         Check((string)report["next"]==ended.EndedNext() && (string)report["license"]=="trial_ended","an ended trial replaces the setup advice in the status result");
         report=new Dictionary<string,object>{{"next","On iPhone: Control Center > Screen Mirroring"}};
         Doctor.WithLicense(report,LicenseState.Parse(Licence(LicenseState.Trial,3)));
         Check(((string)report["next"]).StartsWith("On iPhone",StringComparison.Ordinal) && (int)report["trial_days_left"]==3,"a running trial keeps the setup advice");
         report=new Dictionary<string,object>{{"next","x"}};Doctor.WithLicense(report,LicenseState.Unknown);
         Check((string)report["next"]=="x" && (string)report["license"]=="unknown" && report.Count==2,"unknown changes nothing else");}
        // The command-line status batch on a locked receiver: no picture, so it fails, and its
        // error line still carries the licence and the trial-ended next (asked before any frame).
        {var locked=Program.ErrorResult("No frame from the receiver",false,ended);
         Check((string)locked["status"]=="error" && (string)locked["license"]=="trial_ended" && (string)locked["next"]==ended.EndedNext()
             && (bool)locked["input_may_have_been_submitted"]==false && (bool)locked["replayed"]==false && !locked.ContainsKey("trial_days_left"),"status on a locked receiver reports the ended trial in its error line");
         var adminLocked=Program.ErrorResult("No frame from the receiver",false,LicenseState.Parse(Licence(LicenseState.Inactive,LicenseState.DaysUnknown,1)));
         Check(((string)adminLocked["next"]).EndsWith(LicenseState.BuyAsAdministrator,StringComparison.Ordinal),"status on a locked copy running as administrator says why Buy is hidden");
         var meta=Meta(42,(long)Frames.GetTickCount64());LicenseState.Parse(Licence(LicenseState.Trial,2)).Apply(meta);
         Check((string)meta["license"]=="trial" && (int)meta["trial_days_left"]==2 && !meta.ContainsKey("next"),"status with a picture adds the trial facts and no next");
         var plain=Program.ErrorResult("x",true,null);
         Check(plain.Count==4 && !plain.ContainsKey("license") && (bool)plain["input_may_have_been_submitted"],"a batch without status keeps its error line as it was");}
        Check(McpServer.FailureNext(ended)=="Nothing was sent to the phone. "+ended.EndedNext()
            && McpServer.FailureNext(LicenseState.Unknown).Contains("Call phoneport_status for the next setup step")
            && McpServer.FailureNext(LicenseState.Parse(Licence(LicenseState.Full,LicenseState.DaysUnknown))).Contains("Call phoneport_status"),
            "a tool failure's next names the ended trial, and setup advice otherwise");
        LicenseState.Quiet=true; // asks processes that have no PhonePort window on purpose
        try {
            Check(LicenseState.ReferenceEquals(Desktop.AskLicense(Process.GetCurrentProcess().Id),LicenseState.Unknown)
                && LicenseState.ReferenceEquals(Desktop.AskLicense(0x7FFFFFF0),LicenseState.Unknown),"a process without a PhonePort window is not asked and reads as unknown");
        } finally { LicenseState.Quiet=false; }
    }
    static void PipeRoundTrip(bool stall,bool retained=false,bool inspect=false,bool save=false,bool mcp=false) {
        int pid=Process.GetCurrentProcess().Id;Exception error=null;
        using(var server=new NamedPipeServerStream("AirWindows.Frames."+pid,PipeDirection.InOut,1,PipeTransmissionMode.Byte,PipeOptions.Asynchronous)) {
            var worker=new Thread(()=>{
                try {
                    server.WaitForConnection();
                    if(stall){Thread.Sleep(2100);return;}
                    var values=Meta(pid,(long)Frames.GetTickCount64());
                    if(retained)values["received_tick_ms"]=(long)Frames.GetTickCount64()-60000;
                    if(inspect){values["ok"]=false;values["image_bytes"]=0;values["error"]="no_active_frame";}
                    byte[] meta=Encoding.UTF8.GetBytes(Frames.Json.Serialize(values)),ppm=inspect?new byte[0]:Ppm();
                    byte[] size=BitConverter.GetBytes(meta.Length);server.Write(size,0,4);server.Write(meta,0,meta.Length);server.Write(ppm,0,ppm.Length);
                    if(server.ReadByte()!=75)throw new Exception("Missing frame acknowledgement");
                } catch(Exception e){error=e;}
            });worker.IsBackground=true;worker.Start();
            if(stall)Reject(()=>{using(var f=Frames.Read(pid)){}},"bounded stalled-pipe read");
            else if(save) {
                string path=Path.Combine(Path.GetTempPath(),"PhonePort-snapshot-test-"+Guid.NewGuid().ToString("N")+".png");
                try {
                    Check(Program.Execute(pid,new Plan("snapshot '"+path+"'"),new Targets(null),false)==0,"standalone snapshot command over real pipe");
                    using(var image=new Bitmap(path))Check(image.Width==2 && image.GetPixel(0,0).R==255,"snapshot saves actual decoded pixels");
                    var saved=Frames.Json.Deserialize<Dictionary<string,object>>(File.ReadAllText(Path.ChangeExtension(path,".json")));
                    Check(Frames.Number(saved,"frame_age_ms")>=60000 && !Frames.Flag(saved,"frame_fresh") && Frames.Text(saved,"purpose")=="inspection_only","snapshot sidecar retains age and inspection purpose");
                }finally{File.Delete(path);File.Delete(Path.ChangeExtension(path,".json"));}
            }
            else if(mcp) {
                var tools=new McpServer(0,false,1280);tools.Resolve=()=>pid;
                var result=Member(Rpc(tools,"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"phoneport_screenshot\",\"arguments\":{}}}"),"result");
                var content=(object[])result["content"];var picture=(Dictionary<string,object>)content[0];
                var facts=(Dictionary<string,object>)McpServer.Json.DeserializeObject((string)((Dictionary<string,object>)content[1])["text"]);
                Check(!result.ContainsKey("isError") && (string)picture["type"]=="image" && (string)picture["mimeType"]=="image/jpeg","MCP screenshot returns a JPEG over a real pipe");
                using(var image=new Bitmap(new MemoryStream(Convert.FromBase64String((string)picture["data"]))))Check(image.Width==2 && image.Height==2,"MCP screenshot keeps a small picture at its own size");
                Check(Convert.ToInt32(facts["width"])==2 && Convert.ToInt64(facts["frame_age_ms"])>=60000 && ((string)facts["note"]).Contains("still"),"MCP screenshot gives its size and says a kept picture is old");
            }
            else using(var frame=Frames.Read(pid,retained,inspect))Check(inspect?frame.Image==null && !Frames.Flag(frame.Meta,"ok"):frame.Width==2 && frame.Image.GetPixel(0,0).R==255,"real pipe image/status decoding");
            Check(worker.Join(3000),"pipe test worker finished");
            if(!stall && error!=null)throw error;
        }
    }
    internal static int Run() {
        Check(Marshal.SizeOf(typeof(Desktop.Input))==40,"x64 INPUT ABI");
        var plan=new Plan("tap 12 34; type 'text with spaces; and semicolon'; wait 20; shot 'C:\\test folder\\phone.png' .5");
        Check(plan.Commands.Count==4 && plan.Input && plan.Control,"batch parser");
        Check(plan.Commands[1].Args[0]=="text with spaces; and semicolon","quoted text");
        Check(plan.Commands[3].Args[0]=="C:\\test folder\\phone.png","Windows paths");
        Check(new Plan("status; preflight").Control && !new Plan("status; shot frame.png").Input,"observation does not require input");
        Check(!new Plan("snapshot 'idle image.png'").Input,"snapshot never takes input focus");
        Reject(()=>new Plan("snapshot idle.png; tap 1 2"),"retained snapshot cannot authorize input");
        Reject(()=>new Plan("tap 1 2; snapshot idle.png"),"retained snapshot cannot verify an action");
        Check(new Plan("wake; tap 1 2").Input,"wake may precede input");
        Reject(()=>new Plan("tap 1 2; wake"),"wake must come first");
        Reject(()=>new Plan("wake 1 2"),"wake takes no arguments");
        Reject(()=>new Plan("wake; snapshot idle.png"),"retained snapshot cannot follow wake");
        foreach(string script in new[]{"", "tap 1 2; typo", "tap NaN 3", "tap Infinity 0", "tap -1 0", "swipe 1 2 3 4 5000", "down 1 2", "up 1 2", "down 1 2; down 2 3; up 1 2", "down 1 2;wait 2000;up 1 2", "type 'snowman \u2603'", "type ''", "key f13", "key a", "key cmd+cmd+a", "key hyper+a", "key cmd+", "type 'bell\u0007'", "type '\u0416'", "type 'smile \uD83D\uDE00'", "tapv 1 2", "gov camera", "page right 4", "shot x.png 0", "shot x.jpg", "crop x.png 1 2 0 4", "type 'unterminated"})Reject(()=>new Plan(script),"reject "+script);
        Check(new Plan("down 1 2; move 2 3; wait 50; up 2 3").Commands.Count==4,"bounded drag primitives");
        Reject(()=>new Plan("down 1 2; settle; up 1 2"),"no blocking observation during held input");
        Reject(()=>new Plan("down 1 2; shot frame.png; up 1 2"),"release before frame I/O");
        Check(new Plan("type 'a\r\nb'").Commands[0].Args[0]=="a\nb","normalize CRLF");
        Check(Plan.Key("backspace").Vk==8 && Plan.Key("right").Vk==39 && Plan.Key("space").Vk==32,"the keys every receiver maps go as key messages");
        var press=Plan.Key("cmd+h");Check(press.Vk==0 && press.Usage==0x0B && press.Modifiers==PhoneKeys.Command,"cmd+h is usage 0x0B with Command");
        press=Plan.Key("CMD+Shift+Z");Check(press.Vk==0 && press.Usage==0x1D && press.Modifiers==(PhoneKeys.Command|PhoneKeys.Shift),"modifiers combine, in any case");
        press=Plan.Key("option+left");Check(press.Vk==0 && press.Usage==0x50 && press.Modifiers==PhoneKeys.Option,"option+left moves by word");
        press=Plan.Key("shift+tab");Check(press.Vk==0 && press.Usage==0x2B && press.Modifiers==PhoneKeys.Shift,"a modified named key goes as a shortcut");
        press=Plan.Key("escape");Check(press.Vk==0 && press.Usage==0x29 && press.Modifiers==0,"escape is new in 1.0.3 and goes as a shortcut message");
        Check(Plan.Key("delete").Usage==0x4C && Plan.Key("pageup").Usage==0x4B && Plan.Key("pagedown").Usage==0x4E && Plan.Key("cmd+0").Usage==0x27 && Plan.Key("ctrl+1").Usage==0x1E,"named keys and digits");
        Check(new Plan("key cmd+shift+z; type 'na\u00EFve \u201Cquote\u201D \u2014 5\u20AC\u00A0ok'").Commands.Count==2,"a batch takes shortcuts and Option characters");
        Check(PhoneKeys.OptionCharacters.Length==88 && new HashSet<char>(PhoneKeys.OptionCharacters).Count==88,"88 distinct Option characters, as in key_strokes.h");
        Check(PhoneKeys.Refusal("caf\u00E9 \u00FCber \u00F1 \u00C7a \u2018x\u2019 \u2026 \u00A0\t\n")==null,"accents, quotes, ellipsis, no-break space, tab and newline can be typed");
        Check(PhoneKeys.Refusal("ok \u0416")=="Text not sent: \"\u0416\" cannot be typed on the iPhone's U.S. keyboard layout.","a refusal names the character, as the receiver's status line does");
        Check(PhoneKeys.Refusal("a\uD83D\uDE00").Contains("\"\uD83D\uDE00\""),"an emoji is named whole");
        Check(PhoneKeys.Refusal("a\u0007").Contains("U+0007"),"an invisible character is named by its code");
        Check(PhoneKeys.Refusal("a\u200B").Contains("U+200B") && PhoneKeys.Refusal("e\u0301").Contains("U+0301"),"zero-width and combining characters are named by code");
        Check(PhoneKeys.StrokeEstimate("abc")==3 && PhoneKeys.StrokeEstimate("caf\u00E9")==5,"stroke estimate counts dead-key accents as two strokes");
        Check(PhoneKeys.Refusal(new string('a',PhoneKeys.TypeLimit))==null,"length is checked separately");
        Reject(()=>PhoneKeys.CheckText(new string('a',PhoneKeys.TypeLimit+1),""),"type is still bounded to 1,024 characters");
        Check(Desktop.InputMessage==0x8028 && Desktop.InputReply==0x50503031,"the Home and shortcut message matches the receiver's WM_APP_IOSCTL_INPUT");
        var portrait=Desktop.Map(new Rectangle(100,20,1000,1000),500,1000,0,0);
        Check(portrait.X==350 && portrait.Y==20,"portrait letterbox");
        var landscape=Desktop.Map(new Rectangle(-1800,-100,1600,1000),1600,800,1599,799);
        Check(landscape.X==-201 && landscape.Y==799,"landscape and negative monitor origin");
        Check(Desktop.Map(new Rectangle(0,0,1000,2000),500,1000,100,200)==new Point(201,401),"DPI-independent source mapping");
        Reject(()=>Desktop.Map(new Rectangle(0,0,100,100),50,50,50,10),"outside source width");
        Reject(()=>Desktop.Map(new Rectangle(0,0,0,100),50,50,1,1),"empty video rectangle");
        // Background input: the same mapping into the picture area's own coordinates, then the
        // window message a real mouse would have produced. Values from a run on 2026-11-20.
        Check(Desktop.Map(new Rectangle(0,0,560,1124),498,1080,249,884)==new Point(280,920),"background input maps a phone pixel into the picture area");
        Check(Desktop.Pack(new Point(280,920))==new IntPtr((920<<16)|280),"a posted pointer position carries x in the low word and y in the high word");
        Check(Desktop.MouseMessage(Desktop.MoveFlag)==0x200 && Desktop.MouseMessage(Desktop.LeftDown)==0x201 && Desktop.MouseMessage(Desktop.LeftUp)==0x202
            && Desktop.MouseMessage(Desktop.RightDown)==0x204 && Desktop.MouseMessage(Desktop.RightUp)==0x205 && Desktop.MouseMessage(64)==0,"pointer events map to their window messages");
        Check(Desktop.PersonHasPhone(true,0) && Desktop.PersonHasPhone(true,6000) && Desktop.PersonHasPhone(true,Desktop.PersonHoldMs-1),"PhonePort in front and a person at the PC: scripted input stands back");
        Check(!Desktop.PersonHasPhone(false,0) && !Desktop.PersonHasPhone(true,Desktop.PersonHoldMs) && !Desktop.PersonHasPhone(true,-5),"another window in front, or nobody at the PC for a minute: scripted input may run");
        // From 1.0.5 the receiver reports the wait its owner chose and their last input to its window.
        {long idle;int wait;
         Check(Desktop.ParsePerson(Desktop.PersonReply|(10L<<32)|4200L,out idle,out wait) && idle==4200 && wait==10000,"the receiver's answer carries the wait and the time since the person's input");
         Check(Desktop.ParsePerson(Desktop.PersonReply|Desktop.NoPersonInput,out idle,out wait) && idle==-1 && wait==0,"no person input in this run, wait off");
         Check(!Desktop.ParsePerson(0,out idle,out wait) && !Desktop.ParsePerson(Desktop.InputReply,out idle,out wait),"an older receiver's answer is not read as the person's state");
         Check(Desktop.ParsePerson(Desktop.PersonReply|(0xFFFFL<<32)|1L,out idle,out wait) && wait==3600000,"an absurd wait is capped at an hour");}
        Check(Desktop.PersonHasPhone(true,4200,10000) && !Desktop.PersonHasPhone(true,10000,10000) && !Desktop.PersonHasPhone(false,4200,10000),"the chosen wait holds an agent back only while PhonePort is in front");
        Check(!Desktop.PersonHasPhone(true,0,0) && !Desktop.PersonHasPhone(true,-1,10000),"wait off, or a window nobody has used: an agent may act at once");
        Check(Desktop.PersonTookPhone(300,2000) && !Desktop.PersonTookPhone(2500,2000) && !Desktop.PersonTookPhone(-1,2000),"input to the window after a batch began stops it, whatever the wait");
        {string held=Desktop.HeldMessage(4200,10000);
         Check(held.Contains("someone is using the phone") && held.Contains("used 4 s ago") && held.Contains("for 10 s") && held.Contains("about 6 s"),"a held-back agent is told how long to wait");}
        WheelChecks();
        LicenseChecks();
        int released=0;
        Reject(()=>Desktop.WithRelease(()=>{},()=>{throw new Exception("body");},()=>released++),"gesture body failure");
        Reject(()=>Desktop.WithRelease(()=>{throw new Exception("press");},()=>{},()=>released++),"partial press failure");
        Check(released==2,"release executes on both failures");
        string caughtMsg=null;
        try { Desktop.WithRelease(()=>{},()=>{throw new InvalidOperationException("primary");},()=>{throw new IOException("cleanup");}); }
        catch(Exception e) { caughtMsg=e.Message; }
        Check(caughtMsg=="primary","WithRelease preserves primary exception when cleanup also throws");
        bool competingRejected=false;
        using(var lease=new InputLease(Process.GetCurrentProcess().Id)) {
            var contender=new Thread(()=>{try{using(var competing=new InputLease(Process.GetCurrentProcess().Id)){} }catch(InvalidOperationException){competingRejected=true;}});
            contender.Start();Check(contender.Join(1000) && competingRejected,"concurrent input batch rejected");
        }
        using(var lease=new InputLease(Process.GetCurrentProcess().Id))Check(true,"input lease released after completion");
        long now=(long)Frames.GetTickCount64();var m=Meta(42,now);Frames.Validate(m,42,now);Frames.RequireControl(m,now);Check(true,"valid frame and control metadata");
        Check(!Frames.Drained(m,now+1),"old idle status does not acknowledge new input");
        Check(Frames.Drained(m,now),"fresh focused idle status");
        var canceled=new Dictionary<string,object>(m);canceled["control_focused"]=false;
        Reject(()=>Frames.Drained(canceled,now),"receiver cancellation is not successful input");
        foreach(string key in new[]{"generation","width","height","image_bytes"}) {
            var bad=new Dictionary<string,object>(m);bad[key]=0;Reject(()=>Frames.Validate(bad,42,now),"bad "+key);
        }
        var stale=new Dictionary<string,object>(m);stale["received_tick_ms"]=now-1001;Reject(()=>Frames.Validate(stale,42,now),"stale frame");
        Frames.Validate(stale,42,now,true);Check(true,"explicit retained snapshot permits old pixels");
        var paused=new Dictionary<string,object>(stale);paused["mirror_paused"]=true;
        Reject(()=>Frames.Validate(paused,42,now,true),"snapshot rejects pause");
        paused["mirror_paused"]=false;paused["mirror_active"]=false;
        Reject(()=>Frames.Validate(paused,42,now,true),"snapshot rejects disconnect");
        paused["mirror_active"]=true;paused["status_tick_ms"]=now-1001;
        Reject(()=>Frames.Validate(paused,42,now,true),"old status cannot authorize a retained snapshot");
        var legacy=new Dictionary<string,object>(m);legacy.Remove("status_tick_ms");
        Frames.Validate(legacy,42,now);Check(true,"legacy fresh capture remains compatible");
        Reject(()=>Frames.Validate(legacy,42,now,true),"old receiver cannot claim active retained image");
        Check(Doctor.Select(new[]{42},0)==42 && Doctor.Select(new[]{42,43},43)==43,"doctor selects only unambiguous or explicit receiver");
        Reject(()=>Doctor.Select(new int[0],0),"doctor reports no receiver");
        Reject(()=>Doctor.Select(new[]{42,43},0),"doctor refuses arbitrary receiver");
        Reject(()=>Doctor.Select(new[]{42},43),"doctor rejects absent requested PID");
        Check(Doctor.StartHint(true).Contains("phoneport --frames") && !Doctor.StartHint(true).Contains("Start-PhonePort.cmd")
            && Doctor.StartHint(false).Contains("Start-PhonePort.cmd") && Doctor.StartHint(false).IndexOf("airwindows",StringComparison.OrdinalIgnoreCase)<0,
            "doctor names the Store install's start, not the ZIP's");
        Check(StartMenuLaunch.ShouldPause(0,false,false,1)
            && !StartMenuLaunch.ShouldPause(0,false,false,2) && !StartMenuLaunch.ShouldPause(0,false,false,0)
            && !StartMenuLaunch.ShouldPause(1,false,false,1) && !StartMenuLaunch.ShouldPause(0,true,false,1)
            && !StartMenuLaunch.ShouldPause(0,false,true,1),
            "only a no-argument start in its own console window waits for Enter");
        Check(StartMenuLaunch.Message.Contains("iosctl --help") && StartMenuLaunch.Message.Contains("https://graniteai.co/PhonePort/Support"),
            "the Start menu message names iosctl --help and the support page");
        Check(StartMenuLaunch.ConsoleProcesses()!=1 || Console.IsOutputRedirected || Console.IsInputRedirected,
            "the self-test itself, run from a terminal or with redirected output, is not treated as a Start menu launch");
        Check(Receiver.IsReceiverName("PhonePort") && Receiver.IsReceiverName("AirWindowsNative") && Receiver.IsReceiverName("AirWindows")
            && !Receiver.IsReceiverName("iosctl"),"receiver discovery accepts PhonePort.exe and the exe names from before the rename");
        Check(DataFolder.ForFamily("Example.App_abc123").EndsWith(@"\Packages\Example.App_abc123\LocalState",StringComparison.OrdinalIgnoreCase)
            && DataFolder.Classic().EndsWith(@"\AirWindows",StringComparison.OrdinalIgnoreCase),"data folder paths for packaged and unpackaged receivers");
        {string basis;var own=DataFolder.Resolve(Process.GetCurrentProcess().Id,out basis);
         Check(DataFolder.OwnFamily()==null?basis=="receiver_unpackaged" && own==DataFolder.Classic():basis=="receiver_package","data folder follows the process's package identity");}
        {string basis,note;DataFolder.Resolve(0x7FFFFFF0,out basis,out note);
         Check(basis=="receiver_unknown" && note!=null && note.Contains("assumed"),"a receiver that cannot be inspected is reported as unknown, with the assumption");}
        Check(Doctor.Assess(m,42,now).ready,"doctor ready with unfocused fresh control");
        var diagnostic=new Dictionary<string,object>(m);diagnostic["control_focused"]=false;
        Check(Doctor.Assess(diagnostic,42,now).ready,"doctor does not require focus or take it");
        diagnostic["control_busy"]=true;Check(Doctor.Assess(diagnostic,42,now).code=="input_busy","doctor identifies active input");
        diagnostic["control_busy"]=false;diagnostic["control_ready"]=false;
        Check(Doctor.Assess(diagnostic,42,now).code=="control_not_ready","doctor identifies pairing or binding");
        diagnostic["control_tick_ms"]=now-1001;
        Check(Doctor.Assess(diagnostic,42,now).code=="control_status_stale","doctor catches stalled control updates");
        Check(Doctor.Assess(stale,42,now).code=="idle_image","doctor distinguishes idle from disconnect");
        diagnostic["mirror_paused"]=true;Check(Doctor.Assess(diagnostic,42,now).code=="mirror_paused","doctor identifies pause");
        diagnostic["mirror_paused"]=false;diagnostic["ok"]=false;
        Check(Doctor.Assess(diagnostic,42,now).code=="no_picture","doctor diagnoses before first frame");
        diagnostic["mirror_active"]=false;Check(Doctor.Assess(diagnostic,42,now).code=="not_mirroring","doctor identifies no mirror");
        Reject(()=>Frames.Validate(m,43,now),"wrong receiver PID");
        var wrong=new Dictionary<string,object>(m);wrong["source"]="selftest";Reject(()=>Frames.Validate(wrong,42,now),"synthetic frame rejected in normal client");
        wrong=new Dictionary<string,object>(m);wrong["control_ready"]=false;Reject(()=>Frames.RequireControl(wrong,now),"not ready");
        wrong=new Dictionary<string,object>(m);wrong["control_tick_ms"]=now-1001;Reject(()=>Frames.RequireControl(wrong,now),"stale readiness");
        wrong=new Dictionary<string,object>(m);wrong["control_peer"]="unbound";Reject(()=>Frames.RequireControl(wrong,now),"missing phone identity");
        using(var frame=new PhoneFrame{Meta=m,Image=Frames.Decode(Ppm(),2,2)}) {
            Check(frame.Image.GetPixel(1,0).G==255 && frame.Image.GetPixel(0,1).B==255,"PPM row and channel ordering");
            var session=new FrameSession();session.Check(frame,true);m["control_epoch"]=2;
            Reject(()=>session.Check(frame,true),"binding change aborts batch");m["control_epoch"]=1;
            var a=Vision.Sample(frame.Image);Check(Vision.Difference(a,a)==0,"unchanged pixels");
            byte[] b=new byte[a.Length];for(int i=0;i<b.Length;i++)b[i]=(byte)(a[i]>127?0:255);
            Check(Vision.Difference(a,b)==1000,"changed pixels");
            Reject(()=>Vision.Difference(null,a),"missing baseline is not success");
            string dir=Path.Combine(Path.GetTempPath(),"PhonePort-iosctl-test-"+Guid.NewGuid().ToString("N"));Directory.CreateDirectory(dir);
            try {
                string path=Path.Combine(dir,"phone.png");Vision.Save(frame,path,1,new Rectangle(0,0,2,2));
                Check(File.Exists(path) && File.Exists(Path.ChangeExtension(path,".json")),"PNG and metadata saved");
                Reject(()=>Vision.Save(frame,path,1,new Rectangle(1,1,2,2)),"invalid crop");
                string map=Path.Combine(dir,"targets.json");File.WriteAllText(map,"{\"width\":2,\"height\":2,\"targets\":{\"sample\":[1,1]}}");
                Check(new Targets(map).Get("sample",frame)[0]==1,"portable target map");
                Reject(()=>new Targets(map).Get("missing",frame),"unknown target");
                string badMap=Path.Combine(dir,"bad-targets.json");File.WriteAllText(badMap,"{\"width\":2,\"height\":2,\"targets\":[]}");
                Reject(()=>new Targets(badMap),"malformed target map rejected with ArgumentException");
                Check(Vision.Grid(frame.Image,45)!=null,"LockBits grid runs cleanly");
            } finally {
                foreach(string file in new[]{"phone.png","phone.json","targets.json","bad-targets.json"})if(File.Exists(Path.Combine(dir,file)))File.Delete(Path.Combine(dir,file));
                Directory.Delete(dir); // only our now-empty unique test directory
            }
        }
        Reject(()=>Frames.Decode(new byte[2],2,2),"truncated PPM");
        PipeRoundTrip(false);PipeRoundTrip(true);PipeRoundTrip(false,true);PipeRoundTrip(false,false,true);PipeRoundTrip(false,true,false,true);
        McpChecks();UpdateChecks();PipeRoundTrip(false,true,false,false,true);
        Notifications.SelfTest(Check);
        Program.Output(new{status="passed",checks=count,desktop_input=false,bluetooth=false});return 0;
    }
}
