// PhonePort GPL-3.0-or-later. Lets an idle "iosctl --mcp" server step aside for a Store update.
// Windows refuses to register a new version of the package while any of its apps runs, and an
// agent host keeps this server alive for days. The server watches its own package's catalog
// events; once an update is waiting and nothing uses the phone, Serve ends and Windows can install.
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

static class UpdateWatch {
    const int ErrorInsufficientBuffer=122;
    const uint QueryLimitedInformation=0x1000;
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] static extern int GetCurrentPackageFullName(ref uint length,StringBuilder name);
    [DllImport("kernel32.dll",SetLastError=true)] static extern IntPtr OpenProcess(uint access,bool inherit,int pid);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode,SetLastError=true)] static extern bool QueryFullProcessImageName(IntPtr process,uint flags,StringBuilder name,ref uint size);

    static volatile bool pending;
    static volatile string reason;
    static string ownFullName;
    // The PackageCatalog, held so that it and its event subscriptions are not collected. Typed
    // object so that loading this class never loads a Windows Runtime type.
    static object catalog;
    static readonly object gate=new object();
    static int handlerFailed,pathFailed;
    static string ownFolder;

    // True once an event named another version of this package. Only a failed staging clears it,
    // and only when nothing later was seen.
    internal static bool Pending { get { return pending; } }
    // staging, staged, updating or blocked; null while nothing is pending.
    internal static string Reason { get { return reason; } }
    internal static bool Watching { get { return catalog!=null; } }
    // True once Start went past the identity check and tried to subscribe. The self-test checks
    // that an unpackaged process never gets that far.
    internal static bool Tried { get { return tried; } }
    static volatile bool tried;

    // The step-aside rule: an update waits, no request runs or waits, and no receiver from this
    // install is open.
    internal static bool ShouldStepAside(bool pending,bool requestRunning,bool requestQueued,bool ownReceiverRunning) {
        return pending && !requestRunning && !requestQueued && !ownReceiverRunning;
    }

    // This process's package full name, or null without package identity (source builds, the
    // self-test, the ZIP): kernel32 then answers APPMODEL_ERROR_NO_PACKAGE (15700).
    internal static string PackageFullName() {
        uint length=0;
        if(GetCurrentPackageFullName(ref length,null)!=ErrorInsufficientBuffer || length==0)return null;
        var name=new StringBuilder((int)length);
        return GetCurrentPackageFullName(ref length,name)==0?name.ToString():null;
    }

    // Called once by "iosctl --mcp" before it serves. Without package identity it does nothing.
    // No failure here stops the server: it then runs as before, without the watch.
    internal static void Start() {
        if(catalog!=null)return;
        string own=PackageFullName();
        if(own==null)return;
        ownFullName=own;
        tried=true;
        try {
            catalog=PackageEvents.Subscribe();
            McpServer.Log("watching this package for PhonePort updates");
        }
        catch(Exception e) { McpServer.Log("the update watch is off ("+e.GetType().Name+")"); }
    }

    // Called by the event handlers with the package full names an event carries. One that differs
    // from this process's own means another version is being staged or installed.
    internal static void Saw(string what,string first,string second) {
        if(!Other(first,second))return;
        lock(gate) {
            if(pending && reason==what)return;
            // A late staging progress event does not take back a later state.
            if(pending && what=="staging")return;
            reason=what;pending=true;
        }
        McpServer.Log("a PhonePort update is waiting ("+what+"); this server closes when it is idle and no PhonePort window from this install is open");
    }
    // A staging of another version ended with an error. Only a pending state that came from that
    // staging alone is taken back: a failed download leaves nothing to install.
    internal static void StagingFailed(string name) {
        if(!Other(name,null))return;
        lock(gate) {
            if(!pending || reason!="staging")return;
            pending=false;reason=null;
        }
        McpServer.Log("the PhonePort update download stopped; this server stays open");
    }
    static bool Other(string first,string second) {
        string own=ownFullName;
        if(own==null)return false;
        return (first!=null && !String.Equals(first,own,StringComparison.OrdinalIgnoreCase))
            || (second!=null && !String.Equals(second,own,StringComparison.OrdinalIgnoreCase));
    }
    internal static void HandlerFailed(Exception e) {
        if(Interlocked.Exchange(ref handlerFailed,1)==0)McpServer.Log("an update event could not be read ("+e.GetType().Name+")");
    }

    // True when a receiver runs from the folder this iosctl.exe runs from: that receiver holds this
    // package too. A receiver from another folder (another install, a source build) does not count.
    // A receiver whose program path cannot be read counts as running: stay alive when unsure.
    // Lists the processes once and filters by the receiver names (GetProcessesByName would list
    // them once per name).
    internal static bool OwnReceiverRunning() {
        string mine=OwnFolder();
        Process[] all=Process.GetProcesses();
        try {
            foreach(var p in all) {
                if(!Receiver.IsReceiverName(p.ProcessName))continue;
                int error;
                string path=ImagePath(p.Id,out error);
                if(path==null) {
                    if(Interlocked.Exchange(ref pathFailed,1)==0)McpServer.Log("a PhonePort window's program path could not be read (Win32 error "+error+"); this server stays open while it runs");
                    return true;
                }
                if(SameFolder(path,mine))return true;
            }
            return false;
        }
        finally { foreach(var p in all)p.Dispose(); }
    }
    static string OwnFolder() {
        if(ownFolder!=null)return ownFolder;
        int error;
        string path=ImagePath(Process.GetCurrentProcess().Id,out error);
        if(path==null)path=typeof(UpdateWatch).Assembly.Location;
        ownFolder=Path.GetDirectoryName(path);
        return ownFolder;
    }
    static bool SameFolder(string program,string folder) {
        string a=Path.GetDirectoryName(program);
        return a!=null && folder!=null && String.Equals(a.TrimEnd('\\'),folder.TrimEnd('\\'),StringComparison.OrdinalIgnoreCase);
    }
    // The full path of a process's program; null with the Win32 error when it cannot be read.
    static string ImagePath(int pid,out int error) {
        error=0;
        IntPtr process=OpenProcess(QueryLimitedInformation,false,pid);
        if(process==IntPtr.Zero) { error=Marshal.GetLastWin32Error();return null; }
        try {
            var name=new StringBuilder(1024);uint size=(uint)name.Capacity;
            if(!QueryFullProcessImageName(process,0,name,ref size)) { error=Marshal.GetLastWin32Error();return null; }
            return name.ToString();
        }
        finally { CloseHandle(process); }
    }
}

// Every name of a Windows Runtime type lives here, so that it is loaded only after the identity
// check and inside UpdateWatch.Start's try.
static class PackageEvents {
    [MethodImpl(MethodImplOptions.NoInlining)]
    internal static object Open() { return Windows.ApplicationModel.PackageCatalog.OpenForCurrentPackage(); }
    [MethodImpl(MethodImplOptions.NoInlining)]
    internal static object Subscribe() {
        var catalog=Windows.ApplicationModel.PackageCatalog.OpenForCurrentPackage();
        catalog.PackageStaging+=Staging;
        catalog.PackageUpdating+=Updating;
        return catalog;
    }
    // The Store stages the new version first (seconds), then registers it at once. A staging in
    // progress already counts, so that an idle server can close before the register starts; a
    // staging that ends with an error takes that back.
    static void Staging(Windows.ApplicationModel.PackageCatalog sender,Windows.ApplicationModel.PackageStagingEventArgs e) {
        try {
            if(e.ErrorCode!=null) { UpdateWatch.StagingFailed(Name(e.Package));return; }
            UpdateWatch.Saw(e.IsComplete?"staged":"staging",Name(e.Package),null);
        }
        catch(Exception failure) { UpdateWatch.HandlerFailed(failure); }
    }
    // Seen on 2026-12-12: an update of a running package reports source = this version and
    // target = the new one, then, when Windows refuses (0x80073D02), a complete event with the
    // two swapped and the error set. Either way one of them is another version.
    static void Updating(Windows.ApplicationModel.PackageCatalog sender,Windows.ApplicationModel.PackageUpdatingEventArgs e) {
        try {
            UpdateWatch.Saw(e.IsComplete && e.ErrorCode!=null?"blocked":"updating",Name(e.SourcePackage),Name(e.TargetPackage));
        }
        catch(Exception failure) { UpdateWatch.HandlerFailed(failure); }
    }
    static string Name(Windows.ApplicationModel.Package package) { return package==null?null:package.Id.FullName; }
}
