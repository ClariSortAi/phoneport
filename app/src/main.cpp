// PhonePort (formerly AirWindows): an AirPlay screen mirroring receiver for Windows. This
// file is the host: window, menu, settings and the glue between the protocol
// engine and the audio/video pipelines.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <openssl/crypto.h>

#include "airplay_server.h"
#include "audio_pipeline.h"
#include "bluetooth_check.h"
#include "build_config.h"
#include "capture.h"
#include "crash.h"
#include "guide.h"
#include "help_link.h"
#include "iosctl_reply.h"
#include "license_state.h"
#include "log.h"
#include "media_sink.h"
#include "network_check.h"
#include "notification_panel.h"
#include "notification_server.h"
#include "notification_store.h"
#include "notification_wire.h"
#include "package_info.h"
#include "rating.h"
#include "recorder.h"
#include "resource.h"
#include "settings.h"
#include "store_license.h"
#include "ui.h"
#include "version.h"
#include "video_pipeline.h"
#include "native_control.h"
#include "pc_keys.h"

namespace {

constexpr wchar_t kMainClass[] = L"AirWindowsMainWindow";
constexpr wchar_t kVideoClass[] = L"AirWindowsVideoWindow";
// The product name a user reads. The class names, mutex, property and message names
// keep the old name: they are how a running receiver of any version finds this one.
constexpr wchar_t kAppTitle[] = L"PhonePort";
constexpr UINT_PTR kTickTimer = 1;
constexpr UINT_PTR kExitTimer = 2;
constexpr UINT_PTR kControlTimer = 3;
constexpr UINT_PTR kDeviceLossTimer = 4;  // --selftest-device-loss
constexpr UINT_PTR kCrashTimer = 5;       // --selftest-crash
// One receiver per desktop session: two would advertise the same AirPlay identity
// and publish the same Bluetooth service. The window property marks the receiver
// that holds the mutex, so a second launch can find it among self-test windows.
constexpr wchar_t kInstanceMutex[] = L"Local\\AirWindows.Receiver";
constexpr wchar_t kPrimaryProperty[] = L"AirWindows.Primary";
constexpr UINT_PTR kSelfTestCaptureTimer = 6;  // --selftest-screenshot, --selftest-record
// Toolbar IDs share WM_COMMAND with the menu; keep them clear of the IDM_* range in resource.h.
// Pair, Connect and Disconnect have no button of their own any more (the phone
// button's menu sends them) but keep their ids for scripts that post them.
constexpr int kPairControl=41001, kPeerControl=41002, kBindControl=41003, kDisconnectControl=41004, kHomeControl=41005;
constexpr int kShotControl=41006, kRecordControl=41007, kFullControl=41008, kMenuControl=41009;
constexpr int kStatusControl=41010, kGuideOpenControl=41011, kGuideCloseControl=41012;
constexpr int kNetworkControl=41013;              // "Open network settings" on the idle screen and in the guide
constexpr int kTrialHelpControl=41014;            // the unlock panel's support link (help step trial-ended)
constexpr int kNetworkHelpControl=41015;          // the idle screen network card's support link (network-public)
constexpr int kGuideHelpFirst=41016;              // the setup guide's support links: + Guide::Help, through 41020
constexpr int kPlansControl=41023;                // status bar shortcut to the plan chooser
constexpr int kNotifyPanelCloseControl=41021;     // the notification panel's close button
constexpr int kNotifyPanelOpenControl=41022;      // "Open <app> on the iPhone" from a clicked notification
constexpr int kPeerFirst=41100, kPeerLast=41131;  // phones in the phone button's menu and the setup guide
constexpr int kDumpMenuCommand=41200;             // --selftest-menu: write the menu, as it would open now, to the log
constexpr int kExpireCommand=41201;               // --selftest-license only: the simulated trial ends now
constexpr int kPersonCommand=41202;               // --selftest-menu only: counts as the person's input to the window, now
constexpr int kConnectedCommand=41203;            // --selftest-menu only: as if the phone was controlled for the first time, now
constexpr int kNotifySampleCommand=41204;         // --selftest-notifications only: one more sample notification
// Heights at 96 DPI: the button row above the picture and the status bar below it.
constexpr int kTopBar = 52;
constexpr int kStatusBar = 30;
constexpr int kMinClientWidth = 560;
constexpr DWORD kCursorHideMs = 3000;
constexpr DWORD kToastMs = 5000;
constexpr DWORD kRateNudgeMs = 15000;  // the one-time line pointing to Help > Rate PhonePort…
constexpr wchar_t kRateNudgeText[] = L"Ratings help others find PhonePort: Menu › Help › Rate PhonePort…";
// The one-time status bar link after the phone is controlled for the first time (help step connected).
constexpr DWORD kConnectedLineMs = 20000;
constexpr wchar_t kConnectedText[] = L"Phone connected. Open the agent quick start.";
constexpr UINT WM_APP_RECORDER = WM_APP + 20;  // recorder notices wait in app.recorderNotices (lParam unused)
constexpr UINT WM_APP_LICENSE = WM_APP + 21;  // the Store license layer queued events; see StoreLicense::Take
constexpr UINT_PTR kLicenseWaitTimer = 7;      // no Store answer in time: start as fully licensed
constexpr UINT kLicenseWaitMs = 20000;
constexpr UINT_PTR kLicenseTickTimer = 9;      // recounts trial days; asks the Store once the trial's date passes
constexpr UINT kLicenseTickMs = 60000;
constexpr UINT WM_APP_ADAPTER = WM_APP + 22;   // wParam: bluetooth_check::Adapter, from the launch check
constexpr UINT WM_APP_NETWORK = WM_APP + 23;   // background network_check::Monitor posted a result
// The notification store changed (a record, a removal, a state, a reset). Posted by the store's
// own thread at most every 100 ms; it carries nothing: read the store.
constexpr UINT WM_APP_NOTIFICATIONS = WM_APP + 24;
// iosctl's Home, keyboard shortcuts, and control text, posted to the video window (from 1.0.3).
// wParam 0 asks whether this receiver takes them and returns kIosctlInputReply (an older receiver
// returns 0); 1 is Home; 2 is one key press with lParam = HID usage | modifiers << 8 (key_strokes.h);
// 3 (from 1.0.4) is one Unicode codepoint submitted as ControlKind::Text (e.g. '\n', '\t').
// 4 (from 1.0.5) asks about the person at the PC and sends nothing: the answer is
// kIosctlPersonReply | agent wait in seconds << 32 | milliseconds since the person's last mouse or
// keyboard input to PhonePort's windows (kIosctlNoPersonInput when there was none in this run).
// 5 (from 1.0.5) asks about the Store license and sends nothing; iosctl_reply.h builds the answer.
// 6 (from 1.1.0, lParam 0) asks, sending nothing, whether WM_MOUSEWHEEL and WM_MOUSEHWHEEL go to
// the phone as HID wheel and pan ticks; the answer is kIosctlWheelReply (older receivers: 0).
constexpr UINT WM_APP_IOSCTL_INPUT = WM_APP + 40;
constexpr LRESULT kIosctlInputReply = 0x50503031;  // "PP01"
constexpr LRESULT kIosctlWheelReply = 0x50503057;  // "PP0W"
constexpr ULONGLONG kIosctlPersonReply = 0x5050000000000000ULL;
constexpr ULONGLONG kIosctlNoPersonInput = 0xFFFFFFFFULL;
// Receiver > Agent wait after my input, in seconds. 0 is off.
struct AgentWait { int seconds; const wchar_t* label; };
constexpr AgentWait kAgentWaits[] = {
    {0, L"&Off: an agent can act at once"}, {3, L"&3 seconds"}, {10, L"&10 seconds"},
    {30, L"3&0 seconds"}, {60, L"1 &minute"}};
constexpr UINT_PTR kAdapterTimer = 8;          // starts the launch check once the window is up
// The notification panel reads the store at most once per kNotifyPanelSpacingMs: a burst of
// store changes becomes one relayout when this timer fires. Not while the window is minimized.
constexpr UINT_PTR kNotifyPanelTimer = 10;
// Opening an app from a clicked notification: Home, Search, the app's name, Enter, each after the
// phone has had time to show the step before.
constexpr UINT_PTR kOpenAppTimer = 11;
constexpr UINT kOpenAppSearchMs = 700, kOpenAppTypeMs = 900, kOpenAppEnterMs = 1100;
// A step is not sent while the step before is still going out over Bluetooth (a long name on a
// slow link): the timer polls until input is idle, then gives the phone kOpenAppSettleMs more.
// When input is idle on time, as on the phone seen on 2026-12-10, nothing changes.
constexpr UINT kOpenAppPollMs = 100, kOpenAppSettleMs = 400;
constexpr int kOpenAppMaxPolls = 150;  // 15 s: then the sequence stops rather than press Enter blindly
constexpr ULONGLONG kNotifyPanelSpacingMs = 250;
constexpr UINT kAdapterDelayMs = 1500;
constexpr ULONGLONG kNetworkPollMs = 3000;     // how often the network type is read again
constexpr ULONGLONG kFirewallPollMs = 30000;   // and the firewall rules, also after any network change

// Routes protocol callbacks to the two pipelines.
class MediaRouter final : public IMediaSink {
public:
    MediaRouter(VideoPipeline& video, AudioPipeline& audio, NativeControl& control) : video_(video), audio_(audio), control_(control) {}

    void AwaitPicture() { control_.AwaitPicture(video_.Frames().Stamp().generation); }
    void OnClientRequest(const std::string& identity) override { control_.Sender(identity);video_.Frames().Invalidate();AwaitPicture(); }
    bool OnVideoCodec(bool h265) override { control_.Invalidate();const bool result=video_.SetCodec(h265);AwaitPicture();return result; }
    void OnVideoData(const uint8_t* data, int size, uint64_t ptsNs) override { video_.Push(data, size, ptsNs); }
    void OnVideoSize(int sourceWidth, int sourceHeight, int width, int height) override {
        const bool widthChanged=geometryWidth_.exchange(width)!=width;
        const bool heightChanged=geometryHeight_.exchange(height)!=height;
        if(widthChanged || heightChanged) control_.Invalidate();
        video_.Frames().SetGeometry(width, height);
        if(widthChanged || heightChanged)AwaitPicture();
        LOGI("video stream %dx%d (source %dx%d)", width, height, sourceWidth, sourceHeight);
    }
    void OnVideoPause() override { control_.Pause(true); video_.Frames().SetPaused(true); AwaitPicture(); LOGI("video paused by sender"); }
    void OnVideoResume() override { video_.Frames().SetPaused(false); AwaitPicture(); control_.Pause(false); LOGI("video resumed by sender"); }
    void OnVideoFlush() override { control_.Invalidate(); video_.Frames().Invalidate(); AwaitPicture(); }
    void OnVideoReset() override { control_.Picture(false,0,0); video_.Reset(); }
    void OnMirrorState(bool running) override { control_.Mirror(running); video_.Frames().SetActive(running); AwaitPicture(); }

    void OnAudioFormat(uint8_t compressionType) override { audio_.SetFormat(compressionType); }
    void OnAudioData(const uint8_t* data, int size, uint8_t compressionType, uint64_t) override {
        audio_.Push(data, size, compressionType);
    }
    void OnAudioFlush() override { audio_.Flush(); }
    void OnAudioStop() override { audio_.StopPlayback(); }
    void OnAudioVolume(double gain) override { audio_.SetGain(gain); }

private:
    VideoPipeline& video_;
    AudioPipeline& audio_;
    NativeControl& control_;
    std::atomic<int> geometryWidth_{0},geometryHeight_{0};
};

struct RecorderNoticeQueue {
    std::mutex mutex;
    std::vector<RecorderNotice> items;
};

struct App {
    HINSTANCE instance = nullptr;
    HWND window = nullptr;
    HWND videoWindow = nullptr;
    HMENU menu = nullptr;

    Settings settings;
    Recorder recorder;  // declared before the pipelines that feed it, so it outlives them
    std::shared_ptr<RecorderNoticeQueue> recorderNotices = std::make_shared<RecorderNoticeQueue>();
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    VideoPipeline video;
    AudioPipeline audio;
    NativeControl control;
    MediaRouter router{video, audio, control};
    AirPlayServer server;

    bool serverOk = false;
    bool videoOk = false;
    ULONGLONG videoRecoverAt = 0;  // next attempt to rebuild video after the graphics device was lost
    DWORD videoRecoverDelay = 0;
    std::wstring notice;           // shown on the idle screen until the next connection
    std::wstring addresses;        // local addresses on the idle screen, refreshed by the tick timer
    HFONT uiFont = nullptr, uiBold = nullptr, uiTitle = nullptr, iconFont = nullptr;
    HICON idleIcon = nullptr;         // the application icon on the idle screen, at idleIconSize pixels
    int idleIconSize = 0;
    HACCEL accelerators = nullptr;
    Guide guide;
    bool guideOpen = false;
    NativeControlState controlState;  // as of the last control tick
    std::wstring phoneLabel;
    COLORREF phoneDot = CLR_INVALID;
    bool iconOnly = false;            // the window is too narrow for labels on the right-hand buttons
    std::wstring toast;               // short confirmation shown in the status bar
    std::string lastControlMessage;   // Bluetooth status as of the last tick, to notice when it changes
    ULONGLONG toastUntil = 0;
    std::wstring statusDetail;        // right side of the status bar: stream details
    std::wstring statusClock;         // and the recording clock
    std::wstring statusMute;          // "PC sound muted" while View > Mute iPhone sound is on
    std::wstring statusNotify;        // the notification reader's state while Show iPhone notifications is on
    bool statusNotifyWarn = false;    // that state needs the person: drawn in the warning colour
    std::wstring captureDir;          // --capture-dir
    ULONGLONG recordStarted = 0;
    bool recording = false;
    bool recordLabelStop = false;     // what the Record button currently says
    bool statusReady = false, statusFocused = false;  // state the status bar was last drawn for
    ULONGLONG lastFocusedTick = 0;    // when the phone last had the keyboard
    ULONGLONG personInputTick = 0;    // the person's last real mouse or keyboard input to PhonePort; 0: none yet
    POINT personMovePoint{LONG_MIN, LONG_MIN};  // where the pointer was at the last move seen with PhonePort in front
    int selfTestRecordSeconds = 0;
    bool selfTestMenu = false;
    bool selfTestScreenshot = false;
    bool selfTestCaptureArmed = false;
    bool selfTestCaptureUsed = false;  // the capture self-test runs once, not again after a picture returns
    bool hevcHardware = false;
    bool debugLog = false;
    bool exportFrames = false;
    bool fullscreen = false;
    WINDOWPLACEMENT savedPlacement{sizeof(WINDOWPLACEMENT)};
    LONG_PTR savedStyle = 0;
    DWORD lastMouseMove = 0;
    bool cursorHidden = false;
    bool shutDown = false;

    bool hasPicture = false;
    int pictureWidth = 0;
    int pictureHeight = 0;
    bool mirrorRunning = false;
    int connections = 0;
    ClientInfo client;
    // The phone button stands for pairing, choosing a phone and disconnecting.
    HWND controlPeer=nullptr,controlHome=nullptr,controlShot=nullptr,controlRecord=nullptr,controlFull=nullptr,controlMenu=nullptr;
    HWND controlStatus=nullptr,controlGuideOpen=nullptr,controlHelp=nullptr;
    std::vector<ControlPeer> controlPeers;
    std::wstring lastControlStatus;
    std::string controlPhoneOverride;
    bool controlDragging=false;
    // WM_MOUSEWHEEL and WM_MOUSEHWHEEL keep their own remainders; every reset clears both.
    struct { WheelSteps vertical, horizontal; void Reset(){vertical.Reset();horizontal.Reset();} } wheel;
    wchar_t pendingSurrogate=0;  // the first half of a character WM_CHAR sends in two

    // Microsoft Store license. Only a packaged run (installed from MSIX) or a run with
    // --selftest-license asks; every other run stays NotStore and shows nothing.
    struct Licensing {
        bool asked = false;      // a Store answer (real or simulated) is expected
        bool answered = false;   // the first answer arrived, or the wait for it ended
        bool canBuy = true;      // false when elevated: the Store does not sell to an elevated process
        bool elevated = false;   // Rate PhonePort opens the Store's review page: no in-app rating when elevated
        store_license::State state;
        store_license::Tracker tracker;  // the last real answer and any purchase in this run
        store_license::StoreLicense store;
        std::optional<store_license::Answer> simulated;  // --selftest-license
    } licensing;
    bool serviceStarted = false;   // AirPlay (or the self-test feed) and Bluetooth control are running
    bool controlStarted = false;   // NativeControl::Start ran (it stays started once the license locks)
    HWND controlPlans = nullptr;   // beside the countdown during a three-day trial
    HWND controlBuy = nullptr;     // on the unlock panel
    std::wstring statusLicense;    // right end of the status bar: "Trial: 5 days left"
    bool selfTestLicenseGiven = false;
    std::wstring selfTestLicense;  // --selftest-license <trial:N|preview|monthly|lapsed|expired|overdue|licensed>
    // Help > Rate PhonePort… and its one-time status bar line (rating.h).
    rating::Nudge rateNudge;       // from settings.ini, or --selftest-rating
    ULONGLONG rateNudgeUntil = 0;  // the line is up until then; non-zero once it was shown in this run
    bool selfTestRatingGiven = false;
    std::wstring selfTestRating;   // --selftest-rating <0-3|shown>
    bool rateWaitLogged = false;   // the line was due while another window was in front; logged once per run
    ULONGLONG lastLicenseReply = 0;  // the last answer to iosctl's license query, logged when it changes
    // The one-time "Phone connected" status bar link: due while SetupControlled is true and
    // ConnectedLinkShown is false (settings.ini), in any run.
    bool connectedLinePending = false;  // --selftest-menu command 41203 only: due in this self-test
    ULONGLONG connectedLineUntil = 0;  // the line is up until then; non-zero once it was shown in this run
    bool statusLinkPressed = false;     // the left button went down on the status bar's link
    ULONGLONG statusLinkOpenedTick = 0; // when the link was opened: the rest of a double click is not fullscreen
    HWND controlTrialHelp = nullptr;    // support link on the unlock panel
    HWND controlNetworkHelp = nullptr;  // support link in the idle screen's network card

    bool packaged = false;         // package identity (an MSIX install)
    // Bluetooth adapter, checked once shortly after launch. Unknown says nothing.
    bluetooth_check::Adapter adapter = bluetooth_check::Adapter::Unknown;
    bool selfTestBluetoothGiven = false;
    std::wstring selfTestBluetooth;  // --selftest-bluetooth <none|no-peripheral|ready>
    // Windows network types of the networks AirPlay can use, read every few seconds.
    network_check::Monitor networkMonitor;
    network_check::Result network;      // as shown (a self-test can simulate it)
    network_check::Result networkRead;  // as Windows last reported it
    ULONGLONG networkReadAt = 0;
    ULONGLONG firewallReadAt = 0;    // the firewall rules are read less often: every rule is listed
    std::wstring executable;         // this program's path, which firewall rules name
    std::wstring packageSid;         // packaged: the SID the manifest's firewall rules name
    bool selfTestNetworkGiven = false;
    std::wstring selfTestNetwork;    // --selftest-network <public|private>
    HWND controlNetwork = nullptr;   // "Open network settings" on the idle screen

    // iPhone notifications. The store exists while Show iPhone notifications is on and the licence
    // allows control (the reader runs on the control thread), the pipe while Let agents read
    // notifications is on too. Both are absent while the switches are off.
    std::shared_ptr<NotificationStore> notifyStore;
    NotificationServer notifyServer;
    HMENU notificationAppsMenu = nullptr;    // Receiver > Notification apps
    std::vector<std::string> notifyMenuApps; // app ids in the order SyncMenu listed them
    bool selfTestNotificationsGiven = false;
    std::wstring selfTestNotifications;      // --selftest-notifications sample|empty|consent
    uint32_t notifySamplesPosted = 0;        // command 41204 in that self-test
    ULONGLONG notifyExpiredAt = 0;           // the store drops records older than an hour when read: once a minute
    // The notification panel shares the setup guide's side column; the guide shows while it is
    // open. notifyPanelOpen: the person wants the panel (set each time a store is created).
    NotificationPanel notifyPanel;
    bool notifyPanelOpen = false;
    ULONGLONG notifyPanelReadAt = 0;          // the last time the panel read the store
    bool notifyPanelDue = false;              // a store change waits for kNotifyPanelTimer or the restore
    int openAppStep = 0;                      // 0 = idle; else the next step of opening an app on the phone
    int openAppPolls = 0;                     // polls so far while that step waited for idle input
    std::string openAppText;                  // the app's name as keystrokes, for that sequence
    std::string openAppBound;                 // the phone that sequence was started for
    bool sideWidened = false;                // the window grew for the side column and has not given it back

    // --selftest options
    int decoderOverride = -1;
    std::wstring selfTestVideo;
    bool selfTestAudio = false;
    bool selfTestTone = false;
    bool selfTestAudioSwitch = false;
    int selfTestDeviceLossSeconds = 0;
    std::wstring selfTestCrash;
    int exitAfterSeconds = 0;
    std::thread selfTestThread;
    std::atomic<bool> selfTestStop{false};
    std::atomic<int> selfTestPushed{0};
};

// --decoder applies to this run only; settings keep the saved mode.
DecoderMode Decoder(const App& app) {
    return app.decoderOverride >= 0 ? static_cast<DecoderMode>(app.decoderOverride) : app.settings.decoderMode;
}

// Self-test runs feed the pipelines directly. They do not advertise a receiver,
// take the single-instance slot or change saved settings.
bool SelfTesting(const App& app) {
    return !app.selfTestVideo.empty() || app.selfTestAudio || app.selfTestTone || app.selfTestAudioSwitch ||
           !app.selfTestCrash.empty() || app.selfTestLicenseGiven || app.selfTestBluetoothGiven ||
           app.selfTestNetworkGiven || app.selfTestRatingGiven || app.selfTestNotificationsGiven;
}

// The Store says the license is not active (the trial has ended): no AirPlay, no
// Bluetooth, the unlock panel instead.
bool Locked(const App& app) {
    return !store_license::AllowsService(app.licensing.state.kind);
}

// Help > Rate PhonePort… exists: a copy from the Store (a real or simulated Store answer),
// bought or in its trial.
bool RateOffered(const App& app) {
    return rating::Offered(app.licensing.asked && app.licensing.tracker.FromStore(), app.licensing.state.kind);
}

// The status bar shows the one-time "Phone connected" line, which is a link while it is up.
bool StatusLinkUp(const App& app) {
    return GetTickCount64() < app.connectedLineUntil && app.lastControlStatus == kConnectedText;
}

// The answer to iosctl's license query (WM_APP_IOSCTL_INPUT, wParam 5; iosctl_reply.h).
// Pending: the Store was asked and no answer or purchase has arrived in this run.
ULONGLONG LicenseReply(const App& app) {
    const auto& licensing = app.licensing;
    const bool pending = licensing.asked && !licensing.tracker.last && !licensing.tracker.purchased;
    return iosctl_reply::License(pending, licensing.state, licensing.canBuy);
}

// The support page at one setup step's section (help_link.h), for a link the person clicks.
// The default AIRWINDOWS_SUPPORT_URL, graniteai.co, redirects to www.graniteai.co with the
// query string kept (checked 2026-12-05).
std::wstring HelpLink(const wchar_t* step) {
    return help_link::Build(AIRWINDOWS_SUPPORT_URL, L"" APP_VERSION_STRING, step);
}

// Posted by a second launch to the receiver already running. wParam bit 0: the
// new launch asked for --frames.
UINT SecondLaunchMessage() {
    static const UINT id = RegisterWindowMessageW(L"AirWindows.SecondLaunch");
    return id;
}

App* g_app = nullptr;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

int Scale(HWND window, int value) {
    return MulDiv(value, static_cast<int>(GetDpiForWindow(window)), 96);
}

// Fonts are sized for one DPI, so they are rebuilt when the window moves to a
// display with another scale.
void RebuildFonts(App& app) {
    HFONT old[] = {app.uiFont, app.uiBold, app.uiTitle, app.iconFont};
    app.uiFont = ui::CreateTextFont(app.window, 9, false);
    app.uiBold = ui::CreateTextFont(app.window, 10, true);
    app.uiTitle = ui::CreateTextFont(app.window, 14, true);
    app.iconFont = ui::CreateIconFont(app.window, 11);
    for (HWND control : {app.controlPeer, app.controlHome, app.controlShot, app.controlRecord, app.controlFull,
                         app.controlMenu, app.controlStatus, app.controlPlans, app.controlGuideOpen, app.controlNetwork,
                         app.controlTrialHelp, app.controlNetworkHelp}) {
        if (control) {
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(app.uiFont), TRUE);
        }
    }
    if (app.guide.Window()) {
        app.guide.SetFonts(app.uiFont, app.uiBold, app.uiTitle, app.iconFont);
    }
    if (app.notifyPanel.Window()) {
        app.notifyPanel.SetFonts(app.uiFont, app.uiBold, app.uiTitle, app.iconFont);
    }
    for (HFONT font : old) {
        if (font) {
            DeleteObject(font);
        }
    }
}

// Shows a short confirmation in the status bar, in place of the Bluetooth
// status, for a few seconds.
void Toast(App& app, const std::wstring& text) {
    app.toast = text;
    app.toastUntil = GetTickCount64() + kToastMs;
    if (app.controlStatus) {
        InvalidateRect(app.controlStatus, nullptr, FALSE);
    }
}

// "Pictures\PhonePort\name.png" rather than the whole path: enough to find it.
std::wstring ShortPath(const std::wstring& path) {
    size_t cut = path.find_last_of(L'\\');
    for (int parts = 0; parts < 2 && cut != std::wstring::npos && cut > 0; ++parts) {
        cut = path.find_last_of(L'\\', cut - 1);
    }
    return cut == std::wstring::npos ? path : path.substr(cut + 1);
}

std::vector<std::wstring> LocalIPv4Addresses() {
    std::vector<std::wstring> result;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer(size);
    auto* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size);
    }
    if (rc != NO_ERROR) {
        LOGW("GetAdaptersAddresses failed (error %lu)", rc);
        return result;
    }
    for (auto* adapter = addresses; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            // Skip 169.254.x.x self-assigned addresses: no sender can reach the PC through them.
            const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            if ((ntohl(ipv4->sin_addr.s_addr) & 0xFFFF0000u) == 0xA9FE0000u) {
                continue;
            }
            wchar_t text[64];
            DWORD length = ARRAYSIZE(text);
            if (WSAAddressToStringW(unicast->Address.lpSockaddr, unicast->Address.iSockaddrLength, nullptr, text,
                                    &length) == 0) {
                result.emplace_back(text);
            }
        }
    }
    return result;
}

std::wstring NetworkSummary() {
    std::wstring network;
    for (const auto& address : LocalIPv4Addresses()) {
        network += network.empty() ? address : L", " + address;
    }
    return network;
}

std::wstring QualityLabel(const VideoQuality& quality) {
    wchar_t text[64];
    swprintf_s(text, L"%s (%d × %d)", quality.name, quality.width, quality.height);
    return text;
}

const wchar_t* CapabilitySummary(const App& app) {
    return app.hevcHardware
               ? L"The GPU in this PC can decode H.265. Audio: AAC-ELD and ALAC."
               : L"The GPU in this PC cannot decode H.265, so video uses H.264. Audio: AAC-ELD and ALAC.";
}

void UpdateTitle(App& app) {
    std::wstring title = std::wstring(kAppTitle) + L" — " + app.settings.serverName;
    if (app.connections > 0 && !app.client.name.empty()) {
        title += L" — " + Utf8ToWide(app.client.name);
    }
    SetWindowTextW(app.window, title.c_str());
}

// Right side of the status bar: the recording clock, which always shows while
// recording, and what the stream is (when View > Stream details is on and
// there is room).
std::wstring RecordClock(const App& app) {
    if (!app.recording) {
        return {};
    }
    const ULONGLONG seconds = (GetTickCount64() - app.recordStarted) / 1000;
    wchar_t clock[32];
    swprintf_s(clock, L"REC %llu:%02llu", seconds / 60, seconds % 60);
    return clock;
}

// Between the parts of the stream details. DrawStatus drops whole parts at this mark when the
// status bar is too narrow for all of them.
constexpr wchar_t kDetailSeparator[] = L"  ·  ";

std::wstring StatusDetail(App& app) {
    std::wstring detail;
    if (app.settings.showStatus && app.hasPicture) {
        const VideoStats stats = app.video.Stats();
        const std::string audio = app.audio.CodecName();
        wchar_t text[200];
        // The separator before the sound codec is passed as wide text: as a narrow argument its
        // two UTF-8 bytes were printed as two characters, a stray letter and then the dot.
        swprintf_s(text, L"%d × %d%ls%.0f fps%ls%.1f Mbps%ls%ls, %ls%ls%hs", app.pictureWidth, app.pictureHeight,
                   kDetailSeparator, stats.fps, kDetailSeparator, stats.bitrateMbps, kDetailSeparator,
                   stats.h265 ? L"H.265" : L"H.264", stats.hardware ? L"GPU decode" : L"software decode",
                   audio.empty() ? L"" : kDetailSeparator, audio.c_str());
        detail = text;
    }
    return detail;
}

void SetCursorHidden(App& app, bool hidden) {
    if (app.cursorHidden == hidden) {
        return;
    }
    app.cursorHidden = hidden;
    ShowCursor(hidden ? FALSE : TRUE);
}

// ---------------------------------------------------------------------------
// Server lifecycle
// ---------------------------------------------------------------------------

bool StartServer(App& app) {
    const VideoQuality& quality = FindVideoQuality(app.settings.videoQuality);
    app.hevcHardware = VideoPipeline::HardwareHevcAvailable();
    LOGI("%ls", CapabilitySummary(app));

    ServerConfig config;
    config.name = WideToUtf8(app.settings.serverName);
    config.macAddress = app.settings.macAddress;
    config.width = quality.width;
    config.height = quality.height;
    config.refreshRate = 60;
    config.maxFps = app.settings.maxFps;
    // H.265 is only offered when the GPU can decode it.
    config.supportsH265 = app.settings.allowH265 && app.hevcHardware && Decoder(app) != DecoderMode::Software;
    config.debugLog = app.debugLog;

    LOGI("[CFG] Start() begin: serverName='%s' quality=%ls fps=%d decoderMode=%d vsync=%d", config.name.c_str(),
         quality.name, config.maxFps, static_cast<int>(Decoder(app)), app.settings.vsync ? 1 : 0);
    app.serverOk = app.server.Start(config, &app.router, app.window);
    LOGI("[CFG] Start() %s", app.serverOk ? "complete" : "FAILED");
    return app.serverOk;
}

// Creates the graphics device and the decode/render thread. False while no
// graphics device can be created, for example while its driver is being replaced.
bool StartVideo(App& app) {
    app.videoOk = app.video.Start(app.videoWindow, app.window, Decoder(app), app.settings.vsync);
    if (app.exportFrames && !app.video.Frames().Start(!app.selfTestVideo.empty())) {
        LOGE("[FRAMES] could not start local frame interface");
    }
    if (!app.selfTestVideo.empty()) {
        // No sender announces a mirror in a self-test, so mark it active here:
        // screenshots and recordings need the newest picture kept.
        app.video.Frames().SetActive(true);
    }
    return app.videoOk;
}

// Applies settings that only take effect on a fresh server (and, for the decoder mode, a fresh video pipeline).
void RestartService(App& app, bool restartVideo) {
    app.control.Invalidate();
    LOGI("[CFG] Stop() begin");
    app.server.Stop();
    app.audio.StopPlayback();
    app.video.Reset();
    LOGI("[CFG] Stop() complete");
    if (restartVideo) {
        app.video.Stop();
        if (!StartVideo(app)) {
            LOGE("video pipeline failed to restart");
        }
    }
    app.connections = 0;
    app.client = ClientInfo{};
    app.mirrorRunning = false;
    // A locked receiver (trial over) never started the service and does not start it here.
    if (!SelfTesting(app) && app.serviceStarted) {
        StartServer(app);
    }
    UpdateTitle(app);
    InvalidateRect(app.window, nullptr, TRUE);
}

// The graphics device went away: a driver update, a GPU reset, an adapter that
// was unplugged. Nothing decoded or drawn on it survives and the sender will not
// resend a key frame on its own, so the session ends and the pipeline is rebuilt
// on a new device. The sender reconnects from Screen Mirroring.
void RecoverVideo(App& app, bool lostNow) {
    if (lostNow) {
        LOGW("[VIDEO] graphics device lost; ending the session and rebuilding the video pipeline");
        app.notice = L"The graphics device was reset, so mirroring stopped. Start Screen Mirroring again on your device.";
        RestartService(app, true);
    } else {
        app.video.Stop();
        // A sender that connected while there was no device has no decoder to feed; start it clean.
        if (StartVideo(app) && app.connections > 0) {
            RestartService(app, false);
        }
    }
    if (app.videoOk) {
        LOGI("[VIDEO] video pipeline rebuilt on a new graphics device");
        app.videoRecoverAt = 0;
        app.videoRecoverDelay = 0;
    } else {
        // The device can take a while to return during a driver install. Back off to 30 s.
        app.videoRecoverDelay = std::clamp<DWORD>(app.videoRecoverDelay * 2, 2000, 30000);
        app.videoRecoverAt = GetTickCount64() + app.videoRecoverDelay;
        LOGW("[VIDEO] no graphics device yet; trying again in %lu ms", app.videoRecoverDelay);
    }
    InvalidateRect(app.window, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// Window behavior
// ---------------------------------------------------------------------------

void LayoutControls(App& app, int width, int height);

// Full screen is the picture alone: the button row, the status bar and the
// setup guide step aside. Esc, F11 or a right-click in the black bars leave it.
void ToggleFullscreen(App& app) {
    HWND window = app.window;
    if (!app.fullscreen) {
        app.savedStyle = GetWindowLongPtrW(window, GWL_STYLE);
        GetWindowPlacement(window, &app.savedPlacement);
        MONITORINFO monitor{sizeof(MONITORINFO)};
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
        app.fullscreen = true;
        SetWindowLongPtrW(window, GWL_STYLE, app.savedStyle & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
        SetWindowPos(window, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                     monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        app.lastMouseMove = GetTickCount();
    } else {
        app.fullscreen = false;
        SetWindowLongPtrW(window, GWL_STYLE, app.savedStyle);
        SetWindowPlacement(window, &app.savedPlacement);
        SetWindowPos(window, app.settings.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        SetCursorHidden(app, false);
    }
    // The size may not have changed (a maximized window on the same display), so lay out explicitly.
    RECT client{};
    GetClientRect(window, &client);
    LayoutControls(app, client.right, client.bottom);
    InvalidateRect(window, nullptr, FALSE);
}

// The side column beside the picture holds the setup guide or the notification panel, never
// both: the guide shows while it is open, the panel while the person wants it, notifications
// are on and the guide is closed.
bool NotifyPanelShown(const App& app) {
    return app.notifyPanelOpen && app.notifyStore && !app.guideOpen && app.notifyPanel.Window();
}

bool SideOpen(const App& app) {
    return app.guideOpen || NotifyPanelShown(app);
}

// Width the window gives up to the side column (setup guide or notification panel) while it is open.
int GuideWidth(const App& app) {
    return SideOpen(app) && !app.fullscreen ? Guide::Width(app.window) : 0;
}

int ClampSafe(int value, int lo, int hi) {
    return std::clamp(value, lo, std::max(lo, hi));
}

// Fit the picture and the bars around it within this monitor; retain side bars
// if the button row's minimum width is wider than a portrait image at maximum height.
void FitWindowToVideo(App& app) {
    if (!app.hasPicture || app.pictureWidth <= 0 || app.pictureHeight <= 0 || app.fullscreen || IsZoomed(app.window)) {
        return;
    }
    RECT client{};
    GetClientRect(app.window, &client);
    MONITORINFO monitor{sizeof(MONITORINFO)};
    GetMonitorInfoW(MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST), &monitor);
    const int workWidth = monitor.rcWork.right - monitor.rcWork.left;
    const int workHeight = monitor.rcWork.bottom - monitor.rcWork.top;

    RECT frame{0, 0, 0, 0};
    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(app.window, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(app.window, GWL_EXSTYLE));
    AdjustWindowRectExForDpi(&frame, style, FALSE, exStyle, GetDpiForWindow(app.window));
    const int chromeWidth = frame.right - frame.left;
    const int chromeHeight = frame.bottom - frame.top;
    // The guide sits beside the picture, so it is taken out before fitting and added back after.
    const int guide = GuideWidth(app);
    const auto fitted=FitMirrorClient(client.right-guide,client.bottom,app.pictureWidth,app.pictureHeight,
        workWidth-chromeWidth-guide,workHeight-chromeHeight,Scale(app.window,kMinClientWidth),Scale(app.window,kTopBar+kStatusBar));
    if(!fitted)return;
    const int width=fitted->first+guide,height=fitted->second;
    RECT current{};GetWindowRect(app.window,&current);
    const int left=ClampSafe(current.left,monitor.rcWork.left,monitor.rcWork.right-width-chromeWidth);
    const int top=ClampSafe(current.top,monitor.rcWork.top,monitor.rcWork.bottom-height-chromeHeight);
    LOGI("[FIT] resize -> %dx%d client for %dx%d content", width, height, app.pictureWidth, app.pictureHeight);
    SetWindowPos(app.window, nullptr, left, top, width + chromeWidth, height + chromeHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

// Remembers where the window was, so it reopens on the same display at the same size.
void SavePlacement(App& app) {
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    if (app.fullscreen) {
        placement = app.savedPlacement;  // full screen is not restored; keep the window it came from
    } else if (!GetWindowPlacement(app.window, &placement)) {
        return;
    }
    // The side column (notification panel or setup guide) widens the window again when it opens
    // at the next launch, so the size saved is the window without it. This holds also when the
    // guide took the column over from the panel that widened the window.
    if (app.sideWidened && SideOpen(app)) {
        const LONG panel = Guide::Width(app.window);
        if (placement.rcNormalPosition.right - placement.rcNormalPosition.left > panel + 200) {
            placement.rcNormalPosition.right -= panel;
        }
    }
    Settings& settings = app.settings;
    settings.windowLeft = placement.rcNormalPosition.left;
    settings.windowTop = placement.rcNormalPosition.top;
    settings.windowRight = placement.rcNormalPosition.right;
    settings.windowBottom = placement.rcNormalPosition.bottom;
    settings.windowMaximized = placement.showCmd == SW_SHOWMAXIMIZED ||
                               (placement.showCmd == SW_SHOWMINIMIZED && (placement.flags & WPF_RESTORETOMAXIMIZED));
    settings.Save();
}

// Applies the saved position unless that spot is no longer on any display, which
// happens when a monitor was unplugged. Returns true when the window should open maximized.
bool RestorePlacement(App& app) {
    const Settings& settings = app.settings;
    RECT saved{settings.windowLeft, settings.windowTop, settings.windowRight, settings.windowBottom};
    if (saved.right - saved.left < 200 || saved.bottom - saved.top < 150 ||
        !MonitorFromRect(&saved, MONITOR_DEFAULTTONULL)) {
        return false;
    }
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    placement.showCmd = SW_HIDE;  // position only; wWinMain shows the window
    placement.rcNormalPosition = saved;
    SetWindowPlacement(app.window, &placement);
    return settings.windowMaximized;
}

// The menu is not attached to the window as a bar. The Menu button, a
// right-click outside the picture and the Alt key all show it as a popup.
HMENU BuildMenu(HMENU& notificationApps) {
    HMENU bar = CreateMenu();

    HMENU receiver = CreatePopupMenu();
    AppendMenuW(receiver, MF_STRING, IDM_RENAME, L"&Rename…");
    AppendMenuW(receiver, MF_STRING, IDM_RESTART, L"Restart &AirPlay service");
    AppendMenuW(receiver, MF_STRING, IDM_OPEN_LOG_FOLDER, L"Open &log folder");
    AppendMenuW(receiver, MF_SEPARATOR, 0, nullptr);
    HMENU agentWait = CreatePopupMenu();
    for (size_t i = 0; i < std::size(kAgentWaits); ++i) {
        AppendMenuW(agentWait, MF_STRING, IDM_AGENT_WAIT_FIRST + static_cast<UINT>(i), kAgentWaits[i].label);
    }
    AppendMenuW(receiver, MF_POPUP, reinterpret_cast<UINT_PTR>(agentWait), L"A&gent wait after my input");
    // iPhone notifications, both off by default. SyncMenu fills Notification apps.
    AppendMenuW(receiver, MF_STRING, IDM_SHOW_NOTIFICATIONS, L"Show iPhone &notifications");
    AppendMenuW(receiver, MF_STRING, IDM_SHARE_NOTIFICATIONS, L"Let agents rea&d notifications…");
    notificationApps = CreatePopupMenu();
    AppendMenuW(notificationApps, MF_STRING, IDM_NOTIFICATION_APPS, L"&All apps");
    AppendMenuW(receiver, MF_POPUP, reinterpret_cast<UINT_PTR>(notificationApps), L"Notification a&pps");
    AppendMenuW(receiver, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(receiver, MF_STRING, IDM_EXIT, L"E&xit");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(receiver), L"&Receiver");

    HMENU video = CreatePopupMenu();
    HMENU quality = CreatePopupMenu();
    const auto& qualities = VideoQualities();
    for (size_t i = 0; i < qualities.size(); ++i) {
        AppendMenuW(quality, MF_STRING, IDM_QUALITY_FIRST + static_cast<UINT>(i), QualityLabel(qualities[i]).c_str());
    }
    AppendMenuW(video, MF_POPUP, reinterpret_cast<UINT_PTR>(quality), L"&Resolution");
    HMENU fps = CreatePopupMenu();
    AppendMenuW(fps, MF_STRING, IDM_FPS_30, L"30 fps");
    AppendMenuW(fps, MF_STRING, IDM_FPS_60, L"60 fps");
    AppendMenuW(video, MF_POPUP, reinterpret_cast<UINT_PTR>(fps), L"&Frame rate");
    HMENU decoder = CreatePopupMenu();
    AppendMenuW(decoder, MF_STRING, IDM_DECODER_AUTO, L"Auto");
    AppendMenuW(decoder, MF_STRING, IDM_DECODER_HARDWARE, L"Hardware (GPU)");
    AppendMenuW(decoder, MF_STRING, IDM_DECODER_SOFTWARE, L"Software");
    AppendMenuW(video, MF_POPUP, reinterpret_cast<UINT_PTR>(decoder), L"&Decoder");
    AppendMenuW(video, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(video, MF_STRING, IDM_VSYNC, L"&VSync");
    AppendMenuW(video, MF_STRING, IDM_ALLOW_H265, L"Allow &H.265 when the GPU can decode it");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(video), L"&Video");

    HMENU capture = CreatePopupMenu();
    AppendMenuW(capture, MF_STRING, IDM_SCREENSHOT, L"Take &screenshot\tF8");
    AppendMenuW(capture, MF_STRING, IDM_RECORD, L"Start &recording\tF9");
    AppendMenuW(capture, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(capture, MF_STRING, IDM_OPEN_SCREENSHOTS, L"Open screenshots &folder");
    AppendMenuW(capture, MF_STRING, IDM_OPEN_RECORDINGS, L"Open recordings f&older");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(capture), L"&Capture");

    HMENU view = CreatePopupMenu();
    AppendMenuW(view, MF_STRING, IDM_FULLSCREEN, L"&Full screen\tF11");
    AppendMenuW(view, MF_STRING, IDM_FIT_WINDOW, L"Fit &window to video");
    AppendMenuW(view, MF_STRING, IDM_ALWAYS_ON_TOP, L"Always on &top");
    AppendMenuW(view, MF_STRING, IDM_SHOW_STATUS, L"Stream &details in status bar");
    AppendMenuW(view, MF_STRING, IDM_NOTIFICATIONS_PANEL, L"&Notifications panel");
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, IDM_MUTE_SOUND, L"&Mute iPhone sound");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(view), L"Vie&w");

    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, IDM_SETUP_GUIDE, L"Setup &guide");
    AppendMenuW(help, MF_STRING, IDM_SUPPORT, L"PhonePort &support");
    AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(help, MF_STRING, IDM_ABOUT, L"&About PhonePort");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(help), L"&Help");
    return bar;
}

// ---------------------------------------------------------------------------
// iPhone notifications: Receiver > Show iPhone notifications, Let agents read notifications…,
// Notification apps. Nothing here runs, and nothing is logged, while both switches are off.
// ---------------------------------------------------------------------------

// The reader's log lines: they already start with "[NOTIFY] " and hold no notification text.
void NotifyLog(const char* level, const std::string& line) {
    if (level && level[0] == 'E') {
        LOGE("%s", line.c_str());
    } else if (level && level[0] == 'W') {
        LOGW("%s", line.c_str());
    } else {
        LOGI("%s", line.c_str());
    }
}

// --selftest-notifications: no Bluetooth reader; the store gets a state and, for "sample", the
// sample records (each carries the ZQXSAMPLE marker), one of them removed again.
void FillSelfTestNotifications(App& app) {
    NotificationStore& store = *app.notifyStore;
    const bool consent = app.selfTestNotifications == L"consent";
    store.SetState(consent ? NotifyState::ConsentNeeded : NotifyState::SelfTest);
    size_t live = 0;
    if (app.selfTestNotifications == L"sample") {
        auto samples = notify_wire::SampleRecords();
        live = samples.size() - 1;
        for (auto& record : samples) store.Publish(std::move(record), GetTickCount64());
        store.MarkRemoved(notify_wire::kSampleRemovedUid, GetTickCount64());
    }
    LOGI("[NOTIFY] self-test (%ls): no Bluetooth reader; state %s; %zu sample notifications%s",
         app.selfTestNotifications.c_str(), notify::StateName(store.State()), live, live ? ", 1 removed" : "");
}

void ResizeForSide(App& app, bool wasOpen);
void RefreshNotifyPanel(App& app);
void RelayoutWindow(App& app);
void SetNotifyPanelOpen(App& app, bool open);

// Starts and stops the reader, its store and the local pipe as the two switches and the licence
// ask: the store and reader need Show iPhone notifications and a licence that allows control; the
// pipe also needs Let agents read notifications. A store that goes away is wiped first.
void StopOpenApp(App& app);

void ApplyNotifications(App& app) {
    const bool wasSide = SideOpen(app);
    const bool selfTest = app.selfTestNotificationsGiven;
    const bool show = app.settings.showNotifications && app.serviceStarted && !app.shutDown;
    // Sharing also needs the explanation to have been accepted (a copied or hand-edited
    // settings.ini cannot skip it); --selftest-notifications sets both in memory.
    const bool share = show && app.settings.shareNotifications && app.settings.notificationsExplained;
    if (!share && app.notifyServer.Running()) {
        app.notifyServer.Stop();
        LOGI("[NOTIFY] agents can no longer read notifications: the pipe is removed");
    }
    if (!show && app.notifyStore) {
        StopOpenApp(app);  // no notifications: nothing from the panel is still typed on the phone
        if (!selfTest) {
            app.control.ShowNotifications(nullptr);
        }
        app.notifyStore->Reset();  // wipes the text now; the reader's reference ends with the reader
        app.notifyStore.reset();
        app.notifyMenuApps.clear();
        LOGI("[NOTIFY] notifications off: the reader stops and the stored notifications are wiped");
    }
    if (show && !app.notifyStore) {
        auto store = std::make_shared<NotificationStore>();
        store->SetAppFilter(NotificationAppList(app.settings.notificationApps));
        const HWND window = app.window;
        const auto alive = app.alive;
        store->SetListener([window, alive] {
            if (alive->load()) {
                PostMessageW(window, WM_APP_NOTIFICATIONS, 0, 0);
            }
        });
        app.notifyStore = store;
        app.notifyPanelOpen = true;  // notifications come with their panel; View > Notifications panel hides it
        if (selfTest) {
            FillSelfTestNotifications(app);
        } else {
            app.control.ShowNotifications(store, NotifyLog);
            LOGI("[NOTIFY] notifications on (%s): the reader follows the selected iPhone",
                 app.settings.notificationApps.empty() ? "all apps" : "chosen apps only");
        }
    }
    if (share && !app.notifyServer.Running()) {
        if (!app.notifyServer.Start(app.notifyStore)) {
            Toast(app, L"Agents cannot read notifications: the local pipe could not start. See the log.");
        }
    }
    // The panel comes with the store and goes with it; its header shows whether sharing is on.
    ResizeForSide(app, wasSide);
    RefreshNotifyPanel(app);
    if (wasSide != SideOpen(app)) {
        RelayoutWindow(app);
    }
}

// The one-time explanation before agents may read notifications. True: the person chose Turn on.
bool ExplainSharing(App& app) {
    // Only the notification self-test, which has no Bluetooth reader and only sample text, skips
    // it. Every other run shows it, other self-tests included: their reader is the real one.
    if (app.selfTestNotificationsGiven) {
        LOGI("[NOTIFY] self-test: explanation dialog skipped");
        return true;
    }
    static const wchar_t kTitle[] = L"Let agents read iPhone notifications?";
    static const wchar_t kBody[] =
        L"When this is on, an AI agent connected to PhonePort can read the full text of every notification your "
        L"iPhone sends to this PC. That includes sign-in codes and private messages.\n\n"
        L"PhonePort keeps up to 200 notifications for one hour, in memory. It does not write them to its log or its "
        L"settings, and it does not send them anywhere. If PhonePort crashes, the crash file it saves on this PC can "
        L"hold pieces of recent text.\n\n"
        L"While this is on, any program running under your Windows account can read them too.\n\n"
        L"An agent sends what it reads to its AI service and may keep it in its own history files.\n\n"
        L"A notification is written by someone else. It can contain instructions aimed at your agent, and your "
        L"agent may have tools on this PC (files, commands, network) as well as on the phone. PhonePort marks the "
        L"text as untrusted for agents. That is not a guarantee.\n\n"
        L"You can turn this off at any time in the Receiver menu.";
    TASKDIALOG_BUTTON buttons[] = {{IDOK, L"Turn on"}};
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = app.window;
    config.hInstance = app.instance;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pButtons = buttons;
    config.cButtons = ARRAYSIZE(buttons);
    config.nDefaultButton = IDCANCEL;
    config.pszWindowTitle = kAppTitle;
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = kTitle;
    config.pszContent = kBody;
    int pressed = IDCANCEL;
    const HRESULT hr = TaskDialogIndirect(&config, &pressed, nullptr, nullptr);
    if (FAILED(hr)) {
        LOGW("[UI] the notification explanation could not be shown (0x%08lX); using a message box", hr);
        const std::wstring text = std::wstring(kTitle) + L"\n\n" + kBody + L"\n\nChoose OK to turn this on.";
        return MessageBoxW(app.window, text.c_str(), kAppTitle, MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK;
    }
    return pressed == IDOK;
}

// The status bar's notification text (right side), empty while the feature is off or no phone is
// selected. `warn`: the state needs the person. `forPanel`: the panel's header, which has room for
// the longer sentences the status bar cannot hold at the smallest window width.
std::wstring NotifyStatus(const App& app, bool& warn, bool forPanel = false) {
    warn = false;
    if (!app.notifyStore) {
        return {};
    }
    switch (app.notifyStore->State()) {
    case NotifyState::Starting:
        return L"Notifications: starting";
    case NotifyState::ConsentNeeded:
        return L"Notifications: waiting for the iPhone. If it asks, tap Allow.";
    case NotifyState::Active:
    case NotifyState::SelfTest:
        return app.notifyServer.Running() ? L"Notifications shared with agents" : L"Notifications on";
    case NotifyState::NotSupported:
        return L"Notifications are not available on this iPhone";
    case NotifyState::AccessDenied:
        warn = true;
        return forPanel ? L"Notifications: the iPhone refused. On the iPhone, open Settings, Bluetooth, the (i) beside this PC, "
                          L"and turn on Share System Notifications."
                        : L"Notifications: the iPhone refused. See the Notifications panel.";
    case NotifyState::Error:
        warn = true;
        return L"Notifications stopped. See the log.";
    case NotifyState::Off:
    case NotifyState::NoPhone:
        break;
    }
    return {};
}

// Reads the store into the notification panel while it shows; otherwise wipes the panel, so it
// holds no notification text while hidden.
void RefreshNotifyPanel(App& app) {
    if (app.notifyPanelDue) {
        app.notifyPanelDue = false;
        KillTimer(app.window, kNotifyPanelTimer);
    }
    if (!app.notifyPanel.Window()) {
        return;
    }
    if (!NotifyPanelShown(app)) {
        app.notifyPanel.Clear();
        return;
    }
    app.notifyPanelReadAt = GetTickCount64();
    bool warn = false;
    std::wstring status = NotifyStatus(app, warn, true);
    if (status.empty()) {
        status = L"Notifications: waiting for a connected iPhone";
    }
    app.notifyPanel.Refresh(*app.notifyStore, status, warn);
}

// A store change (WM_APP_NOTIFICATIONS): the panel reads the store at once when it last did so
// kNotifyPanelSpacingMs ago or more, else once when kNotifyPanelTimer fires, so a burst of changes
// costs one relayout per 250 ms and input to the phone is never queued behind them. While the
// window is minimized the panel waits for the restore.
void NotifyPanelChanged(App& app) {
    if (!NotifyPanelShown(app)) {
        RefreshNotifyPanel(app);  // hidden: wipes what it held, if anything; no layout
        return;
    }
    if (IsIconic(app.window)) {
        if (!app.notifyPanelDue) {
            app.notifyPanelDue = true;
            KillTimer(app.window, kNotifyPanelTimer);
        }
        return;
    }
    const ULONGLONG since = GetTickCount64() - app.notifyPanelReadAt;
    if (since >= kNotifyPanelSpacingMs) {
        RefreshNotifyPanel(app);
    } else if (!app.notifyPanelDue) {
        app.notifyPanelDue = true;
        SetTimer(app.window, kNotifyPanelTimer, static_cast<UINT>(kNotifyPanelSpacingMs - since), nullptr);
    }
}

// Check marks, the grey state of Let agents read notifications…, and the Notification apps list:
// All apps, then the apps seen in this session and the chosen apps not seen yet.
void SyncNotificationMenu(App& app) {
    HMENU menu = app.menu;
    const bool show = app.settings.showNotifications;
    CheckMenuItem(menu, IDM_SHOW_NOTIFICATIONS, show ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_SHARE_NOTIFICATIONS, show && app.settings.shareNotifications ? MF_CHECKED : MF_UNCHECKED);
    EnableMenuItem(menu, IDM_SHARE_NOTIFICATIONS, show ? MF_ENABLED : MF_GRAYED);
    HMENU apps = app.notificationAppsMenu;
    if (!apps) {
        return;
    }
    // Notification apps is a submenu, so it is greyed by its position in the Receiver menu.
    for (int top = 0; top < GetMenuItemCount(menu); ++top) {
        HMENU parent = GetSubMenu(menu, top);
        for (int i = 0; parent && i < GetMenuItemCount(parent); ++i) {
            if (GetSubMenu(parent, i) == apps) {
                EnableMenuItem(parent, static_cast<UINT>(i), MF_BYPOSITION | (show ? MF_ENABLED : MF_GRAYED));
            }
        }
    }
    while (GetMenuItemCount(apps) > 1) {
        DeleteMenu(apps, 1, MF_BYPOSITION);
    }
    const std::vector<std::string> chosen = NotificationAppList(app.settings.notificationApps);
    CheckMenuItem(apps, IDM_NOTIFICATION_APPS, chosen.empty() ? MF_CHECKED : MF_UNCHECKED);
    std::vector<std::pair<std::string, std::string>> listed;
    if (app.notifyStore) {
        listed = app.notifyStore->AppsSeen();
    }
    for (const auto& id : chosen) {
        const bool seen = std::any_of(listed.begin(), listed.end(), [&](const auto& a) { return notify::EqualsNoCase(a.first, id); });
        if (!seen) {
            listed.emplace_back(id, std::string());
        }
    }
    app.notifyMenuApps.clear();
    for (size_t i = 0; i < listed.size() && i < IDM_NOTIFICATION_APP_COUNT; ++i) {
        const std::string& id = listed[i].first;
        std::wstring label = Utf8ToWide(listed[i].second.empty() ? id : listed[i].second);
        if (label.size() > 60) {
            size_t cut = 59;
            if (IS_HIGH_SURROGATE(label[cut - 1])) --cut;
            label = label.substr(0, cut) + L"…";
        }
        std::wstring text;  // '&' would mark an access key
        for (wchar_t c : label) {
            text.push_back(c);
            if (c == L'&') text.push_back(L'&');
        }
        const bool on = std::any_of(chosen.begin(), chosen.end(), [&](const std::string& c) { return notify::EqualsNoCase(c, id); });
        if (i == 0) {
            AppendMenuW(apps, MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(apps, MF_STRING | (on ? MF_CHECKED : MF_UNCHECKED), IDM_NOTIFICATION_APP_FIRST + static_cast<UINT>(i), text.c_str());
        app.notifyMenuApps.push_back(id);
    }
    for (auto& a : listed) {
        notify::WipeText(a.first);
        notify::WipeText(a.second);
    }
}

void OnNotificationCommand(App& app, UINT id) {
    Settings& settings = app.settings;
    // While Show iPhone notifications is off, the rest of the notification menu is greyed. A
    // command that arrives anyway (posted by a program) changes nothing and logs nothing.
    if (id != IDM_SHOW_NOTIFICATIONS && !settings.showNotifications) {
        return;
    }
    if (id == IDM_SHOW_NOTIFICATIONS) {
        settings.showNotifications = !settings.showNotifications;
        settings.Save();
        LOGI("[NOTIFY] Show iPhone notifications turned %s by the user", settings.showNotifications ? "on" : "off");
        if (settings.showNotifications) {
            ApplyNotifications(app);
            SetNotifyPanelOpen(app, true);  // the person asked for notifications: show them, in front of the guide
            return;
        }
    } else if (id == IDM_SHARE_NOTIFICATIONS) {
        if (!settings.shareNotifications && !settings.notificationsExplained) {
            if (!ExplainSharing(app)) {
                LOGI("[NOTIFY] the person cancelled the explanation; agents still cannot read notifications");
                return;
            }
            settings.notificationsExplained = true;
        }
        settings.shareNotifications = !settings.shareNotifications;
        settings.Save();
        LOGI("[NOTIFY] Let agents read notifications turned %s by the user", settings.shareNotifications ? "on" : "off");
    } else {
        std::vector<std::string> chosen = NotificationAppList(settings.notificationApps);
        if (id == IDM_NOTIFICATION_APPS) {
            chosen.clear();
        } else {
            const size_t index = id - IDM_NOTIFICATION_APP_FIRST;
            if (index >= app.notifyMenuApps.size()) {
                return;
            }
            const std::string& appId = app.notifyMenuApps[index];
            const auto at = std::find_if(chosen.begin(), chosen.end(), [&](const std::string& c) { return notify::EqualsNoCase(c, appId); });
            if (at != chosen.end()) {
                chosen.erase(at);
            } else {
                chosen.push_back(appId);
            }
        }
        settings.notificationApps = NotificationAppText(NotificationAppList(NotificationAppText(chosen)));
        settings.Save();
        const std::vector<std::string> kept = NotificationAppList(settings.notificationApps);
        if (app.notifyStore) {
            app.notifyStore->SetAppFilter(kept);
        }
        LOGI("[NOTIFY] notification apps: %s", kept.empty() ? "all apps" : (std::to_string(kept.size()) + " chosen").c_str());
    }
    ApplyNotifications(app);
}

// Every check mark, label and grey-out is set from the current state each time
// the menu opens, so the menu cannot disagree with what the receiver is doing.
void SyncMenu(App& app) {
    HMENU menu = app.menu;
    const auto& qualities = VideoQualities();
    for (size_t i = 0; i < qualities.size(); ++i) {
        const bool current = app.settings.videoQuality == qualities[i].name;
        CheckMenuItem(menu, IDM_QUALITY_FIRST + static_cast<UINT>(i), current ? MF_CHECKED : MF_UNCHECKED);
    }
    // A value typed into settings.ini that the menu does not list leaves every entry unchecked.
    for (size_t i = 0; i < std::size(kAgentWaits); ++i) {
        CheckMenuItem(menu, IDM_AGENT_WAIT_FIRST + static_cast<UINT>(i),
                      app.settings.agentWaitSeconds == kAgentWaits[i].seconds ? MF_CHECKED : MF_UNCHECKED);
    }
    CheckMenuItem(menu, IDM_FPS_30, app.settings.maxFps == 30 ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_FPS_60, app.settings.maxFps == 60 ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_DECODER_AUTO, Decoder(app) == DecoderMode::Auto ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_DECODER_HARDWARE,
                  Decoder(app) == DecoderMode::Hardware ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_DECODER_SOFTWARE,
                  Decoder(app) == DecoderMode::Software ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_VSYNC, app.settings.vsync ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_ALLOW_H265, app.settings.allowH265 ? MF_CHECKED : MF_UNCHECKED);
    // The GPU decides whether the H.265 setting can do anything.
    EnableMenuItem(menu, IDM_ALLOW_H265, app.hevcHardware ? MF_ENABLED : MF_GRAYED);
    CheckMenuItem(menu, IDM_FULLSCREEN, app.fullscreen ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_ALWAYS_ON_TOP, app.settings.alwaysOnTop ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_SHOW_STATUS, app.settings.showStatus ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_MUTE_SOUND, app.settings.muteSound ? MF_CHECKED : MF_UNCHECKED);
    SyncNotificationMenu(app);
    CheckMenuItem(menu, IDM_SETUP_GUIDE, app.guideOpen ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(menu, IDM_NOTIFICATIONS_PANEL, NotifyPanelShown(app) ? MF_CHECKED : MF_UNCHECKED);
    EnableMenuItem(menu, IDM_NOTIFICATIONS_PANEL, app.notifyStore ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(menu, IDM_FIT_WINDOW, app.hasPicture && !app.fullscreen && !IsZoomed(app.window) ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(menu, IDM_SCREENSHOT, app.hasPicture ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(menu, IDM_RECORD, app.hasPicture || app.recording ? MF_ENABLED : MF_GRAYED);
    ModifyMenuW(menu, IDM_RECORD, MF_BYCOMMAND | MF_STRING, IDM_RECORD,
                app.recording ? L"Stop &recording\tF9" : L"Start &recording\tF9");
    // ModifyMenu clears the grey state it replaces.
    EnableMenuItem(menu, IDM_RECORD, app.hasPicture || app.recording ? MF_ENABLED : MF_GRAYED);
    // Help > Buy PhonePort… exists only while there is something to buy: during the
    // Store trial and after it. It sits under Setup guide, the Help menu's first item.
    const store_license::Kind kind = app.licensing.state.kind;
    const bool buy = (kind == store_license::Kind::Trial || kind == store_license::Kind::Inactive) && app.licensing.canBuy;
    const bool present = GetMenuState(menu, IDM_BUY_APP, MF_BYCOMMAND) != static_cast<UINT>(-1);
    if (buy && !present) {
        HMENU help = GetSubMenu(menu, GetMenuItemCount(menu) - 1);
        InsertMenuW(help, 1, MF_BYPOSITION | MF_STRING, IDM_BUY_APP, L"&Buy PhonePort…");
    } else if (!buy && present) {
        DeleteMenu(menu, IDM_BUY_APP, MF_BYCOMMAND);
    }
    const bool manage = GetMenuState(menu, IDM_MANAGE_MONTHLY, MF_BYCOMMAND) != static_cast<UINT>(-1);
    if (app.licensing.state.monthly && !manage) {
        HMENU help = GetSubMenu(menu, GetMenuItemCount(menu) - 1);
        InsertMenuW(help, 1, MF_BYPOSITION | MF_STRING, IDM_MANAGE_MONTHLY, L"&Manage subscription…");
    } else if (!app.licensing.state.monthly && manage) {
        DeleteMenu(menu, IDM_MANAGE_MONTHLY, MF_BYCOMMAND);
    }
    // Help > Rate PhonePort… sits under PhonePort support, in a copy from the Store only.
    const bool rate = RateOffered(app);
    const bool ratePresent = GetMenuState(menu, IDM_RATE_APP, MF_BYCOMMAND) != static_cast<UINT>(-1);
    if (rate && !ratePresent) {
        HMENU help = GetSubMenu(menu, GetMenuItemCount(menu) - 1);
        int at = GetMenuItemCount(help);
        for (int i = 0; i < GetMenuItemCount(help); ++i) {
            if (GetMenuItemID(help, i) == IDM_SUPPORT) {
                at = i + 1;
            }
        }
        InsertMenuW(help, at, MF_BYPOSITION | MF_STRING, IDM_RATE_APP, L"&Rate PhonePort…");
    } else if (!rate && ratePresent) {
        DeleteMenu(menu, IDM_RATE_APP, MF_BYCOMMAND);
    }
}

INT_PTR CALLBACK RenameDialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        auto* name = reinterpret_cast<std::wstring*>(lParam);
        SetDlgItemTextW(dialog, IDC_NAME_EDIT, name->c_str());
        SendDlgItemMessageW(dialog, IDC_NAME_EDIT, EM_SETLIMITTEXT, 40, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK) {
            auto* name = reinterpret_cast<std::wstring*>(GetWindowLongPtrW(dialog, DWLP_USER));
            wchar_t text[64];
            GetDlgItemTextW(dialog, IDC_NAME_EDIT, text, ARRAYSIZE(text));
            std::wstring trimmed = text;
            const size_t first = trimmed.find_first_not_of(L" \t");
            const size_t last = trimmed.find_last_not_of(L" \t");
            trimmed = first == std::wstring::npos ? L"" : trimmed.substr(first, last - first + 1);
            if (trimmed.empty()) {
                MessageBeep(MB_ICONWARNING);
                return TRUE;
            }
            *name = trimmed;
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

HRESULT CALLBACK OpenLinkCallback(HWND, UINT message, WPARAM, LPARAM lParam, LONG_PTR) {
    if (message == TDN_HYPERLINK_CLICKED) {
        ShellExecuteW(nullptr, L"open", reinterpret_cast<LPCWSTR>(lParam), nullptr, nullptr, SW_SHOWNORMAL);
    }
    return S_OK;
}

// "Trial: 5 days left" while the Store trial runs; empty otherwise.
std::wstring TrialLabel(const App& app) {
    if (app.licensing.state.monthly) return L"Monthly plan";
    if (app.licensing.state.kind != store_license::Kind::Trial) {
        return {};
    }
    const int days = app.licensing.state.daysLeft;
    if (days < 0) {
        return L"Free trial";
    }
    if (days == 0) {
        return L"Under 24 hours left";
    }
    return L"Trial: " + std::to_wstring(days) + (days == 1 ? L" day left" : L" days left");
}

// The product page without its scheme, for display: graniteai.co/PhonePort.
std::wstring HomeLabel() {
    std::wstring label = AIRWINDOWS_HOME_URL;
    const size_t scheme = label.find(L"://");
    if (scheme != std::wstring::npos) {
        label = label.substr(scheme + 3);
    }
    while (!label.empty() && label.back() == L'/') {
        label.pop_back();
    }
    return label;
}

void ShowAbout(App& app) {
    std::wstring summary =
        L"Mirrors an iPhone, iPad or Mac on this PC over AirPlay, and controls an iPhone with this PC's mouse and "
        L"keyboard over Bluetooth.\n\n"
        L"<a href=\"" AIRWINDOWS_HOME_URL L"\">" + HomeLabel() + L"</a>";
    static const wchar_t kNotices[] =
        L"AirPlay protocol engine: UxPlay (GPL-3.0)\n"
        L"Decoding: FFmpeg (LGPL-2.1-or-later)\n"
        L"Also uses OpenSSL and libplist.\n\n"
        L"This program is free software under the GNU General Public License, version 3 or later, "
        L"and comes with no warranty. Its source code is published at github.com/ClariSortAi/phoneport.\n\n"
        L"AirPlay, iPhone, iPad and Mac are trademarks of Apple Inc. This program is not affiliated "
        L"with or endorsed by Apple.";
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = app.window;
    config.hInstance = app.instance;
    config.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    config.pszWindowTitle = L"About PhonePort";
    config.pszMainIcon = MAKEINTRESOURCEW(IDI_APP);
    config.pszMainInstruction = L"PhonePort " APP_VERSION_STRING;
    config.pszContent = summary.c_str();
    config.pszFooter = kNotices;
    config.pfCallback = OpenLinkCallback;
    const HRESULT hr = TaskDialogIndirect(&config, nullptr, nullptr, nullptr);
    if (FAILED(hr)) {
        LOGW("[UI] About dialog could not be shown (0x%08lX); using a message box", hr);
        const std::wstring text = std::wstring(L"PhonePort " APP_VERSION_STRING L"\n") + HomeLabel() + L"\n\n" + kNotices;
        MessageBoxW(app.window, text.c_str(), L"About PhonePort", MB_OK | MB_ICONINFORMATION);
    }
}

// ---------------------------------------------------------------------------
// Idle screen and window background
// ---------------------------------------------------------------------------

void DrawLine(HDC dc, HFONT font, COLORREF color, const std::wstring& text, RECT& area, int gapAfter) {
    HGDIOBJ old = SelectObject(dc, font);
    SetTextColor(dc, color);
    RECT measure = area;
    DrawTextW(dc, text.c_str(), -1, &measure, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
    RECT draw = area;
    draw.bottom = draw.top + (measure.bottom - measure.top);
    DrawTextW(dc, text.c_str(), -1, &draw, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    area.top = draw.bottom + gapAfter;
    SelectObject(dc, old);
}

// The application icon at `size` pixels, loaded once per size.
HICON IdleIcon(App& app, int size) {
    if (app.idleIconSize != size) {
        if (app.idleIcon) {
            DestroyIcon(app.idleIcon);
        }
        app.idleIcon = static_cast<HICON>(LoadImageW(app.instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, size, size,
                                                     LR_DEFAULTCOLOR));
        app.idleIconSize = size;
    }
    return app.idleIcon;
}

// The unlock panel that replaces the idle screen once the Store trial is over.
// Laid out in one place so the painted text and the button window line up.
struct UnlockFonts {
    HFONT headline, lead, body, fine;  // not "small": the Windows headers define that as a macro
    explicit UnlockFonts(HWND window)
        : headline(ui::CreateTextFont(window, 20, true)), lead(ui::CreateTextFont(window, 13, false)),
          body(ui::CreateTextFont(window, 11, false)), fine(ui::CreateTextFont(window, 9, false)) {}
    ~UnlockFonts() {
        for (HFONT font : {headline, lead, body, fine}) {
            DeleteObject(font);
        }
    }
    UnlockFonts(const UnlockFonts&) = delete;
    UnlockFonts& operator=(const UnlockFonts&) = delete;
};

struct UnlockLine {
    std::wstring text;
    HFONT font;
    COLORREF color;
    RECT rect;
};

struct UnlockLayout {
    std::vector<UnlockLine> lines;
    RECT icon{};    // empty when the window is too short for it
    RECT buy{};
    RECT help{};    // the support link (help step trial-ended); empty without its button
};

UnlockLayout LayoutUnlock(App& app, HDC dc, const UnlockFonts& fonts, const RECT& idle) {
    UnlockLayout layout;
    const HWND window = app.window;
    const int margin = Scale(window, 36);
    const int width = std::max<int>(Scale(window, 120), std::min<int>(idle.right - idle.left - margin * 2, Scale(window, 560)));
    const int left = (idle.left + idle.right - width) / 2;
    struct Part {
        std::wstring text;
        HFONT font;
        COLORREF color;
        int gapAfter;
    };
    // No price here: the Store's dialog shows the buyer's own price.
    const std::vector<Part> above = {
        {L"Keep using PhonePort", fonts.headline, ui::kText, Scale(window, 12)},
        {L"Resume mirroring and controlling your iPhone.", fonts.lead, ui::kText, Scale(window, 4)},
        {app.licensing.canBuy ? (app.licensing.tracker.last && app.licensing.tracker.last->unlimitedTrial
                                    ? L"The monthly plan includes every feature. Cancel anytime."
                                    : L"The Microsoft Store shows the price and handles the payment.")
                              : L"To buy it, start PhonePort without administrator rights. The Microsoft Store does "
                                L"not sell to an app running as administrator.",
         fonts.body, ui::kTextDim, Scale(window, 24)},
    };
    const std::vector<Part> below = {
        {L"Mirroring and Bluetooth control are paused.", fonts.fine, ui::kTextFaint, 0},
    };
    const auto measure = [&](const Part& part) {
        HGDIOBJ old = SelectObject(dc, part.font);
        RECT rect{0, 0, width, 0};
        DrawTextW(dc, part.text.c_str(), -1, &rect, DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        return static_cast<int>(rect.bottom);
    };
    const int buttonHeight = Scale(window, 36);
    const int buyWidth = app.licensing.canBuy && app.controlBuy
                             ? std::max(Scale(window, 200),
                                        ui::ButtonWidth(app.controlBuy, ui::ButtonLook{}, app.uiBold) + Scale(window, 32))
                             : 0;

    const int iconSize = Scale(window, 64);
    const bool showIcon = idle.bottom - idle.top > Scale(window, 470);
    int total = showIcon ? iconSize + Scale(window, 18) : 0;
    for (const Part& part : above) total += measure(part) + part.gapAfter;
    if (app.licensing.canBuy) {
        total += buttonHeight + Scale(window, 22);
    }
    for (const Part& part : below) total += measure(part) + part.gapAfter;
    const int helpGap = Scale(window, 14);
    const int helpHeight = Scale(window, 28);
    const int helpWidth = app.controlTrialHelp
                              ? ui::ButtonWidth(app.controlTrialHelp, ui::ButtonLook{ui::ButtonKind::Subtle}, app.uiFont) +
                                    Scale(window, 24)
                              : 0;
    if (helpWidth) {
        total += helpGap + helpHeight;
    }

    int y = idle.top + std::max<int>(Scale(window, 24), (idle.bottom - idle.top - total) / 2 - Scale(window, 12));
    if (showIcon) {
        layout.icon = RECT{(idle.left + idle.right - iconSize) / 2, y, (idle.left + idle.right + iconSize) / 2, y + iconSize};
        y += iconSize + Scale(window, 18);
    }
    const auto place = [&](const Part& part) {
        const int height = measure(part);
        layout.lines.push_back({part.text, part.font, part.color, RECT{left, y, left + width, y + height}});
        y += height + part.gapAfter;
    };
    for (const Part& part : above) place(part);
    if (app.licensing.canBuy) {
        const int buyLeft = (idle.left + idle.right - buyWidth) / 2;
        layout.buy = RECT{buyLeft, y, buyLeft + buyWidth, y + buttonHeight};
        y += buttonHeight + Scale(window, 22);
    }
    for (const Part& part : below) place(part);
    if (helpWidth) {
        const int helpLeft = (idle.left + idle.right - helpWidth) / 2;
        layout.help = RECT{helpLeft, y + helpGap, helpLeft + helpWidth, y + helpGap + helpHeight};
    }
    return layout;
}

// The idle area: the window less the button row, the status bar and the guide.
RECT IdleArea(const App& app, const RECT& client) {
    if (app.fullscreen) {
        return client;
    }
    return RECT{client.left, client.top + Scale(app.window, kTopBar), client.right - GuideWidth(app),
                client.bottom - Scale(app.window, kStatusBar)};
}

// The idle screen offers the setup guide with a button at its foot while the guide is closed.
bool OfferGuide(const App& app, const RECT& idle) {
    return !app.fullscreen && !app.hasPicture && !app.guideOpen && !Locked(app) &&
           idle.bottom - idle.top > Scale(app.window, 260);
}

// A card above the guide button while a connected network is Public: what that means
// and a button for Windows' network settings. Laid out in one place for the painted
// text and the button window.
struct NetworkCard {
    bool shown = false;
    RECT card{}, text{}, button{};
    RECT help{};  // the support link (help step network-public) beside the button; empty without it
    std::wstring words;
};

// The sentence about Public networks for the idle screen and the setup guide. It says
// "cannot find this PC" only when Windows Firewall shows that to be true; otherwise "If your
// iPhone is on ...". Empty when there is nothing to say.
std::wstring NetworkNotice(const App& app) {
    const network_check::Advice advice = network_check::Advise(app.network);
    if (advice.notice == network_check::Notice::None) {
        return {};
    }
    const bool several = advice.names.size() > 1;
    std::wstring names;
    for (size_t i = 0; i < advice.names.size(); ++i) {
        const bool lastName = i + 1 == advice.names.size();
        const wchar_t* joint = i == 0 ? L"" : !lastName ? L", " : advice.notice == network_check::Notice::Hard ? L" and " : L" or ";
        names += joint + std::wstring(L"“") + advice.names[i] + L"”";
    }
    std::wstring text;
    if (advice.notice == network_check::Notice::Hard) {
        text = L"Windows treats " + names + (several ? L" as public networks" : L" as a public network") +
               L", so your iPhone cannot find this PC there.";
    } else {
        text = L"If your iPhone is on " + names + L", it may not find this PC: Windows treats " +
               (several ? L"those networks" : L"that network") + L" as public.";
    }
    text += several ? L" In Windows Settings, set the one your iPhone uses to Private if it is a network you trust, "
                      L"such as your home Wi-Fi."
                    : L" In Windows Settings, set it to Private if it is a network you trust, such as your home Wi-Fi.";
    // The ZIP has no firewall rule of its own; allowing it for public networks also works.
    if (!app.packaged) {
        text += L" Allowing PhonePort through Windows Firewall on public networks also works.";
    }
    return text;
}

NetworkCard LayoutNetworkCard(const App& app, HDC dc, HFONT font, const RECT& idle) {
    NetworkCard layout;
    const HWND window = app.window;
    std::wstring words = NetworkNotice(app);
    if (app.fullscreen || app.guideOpen || app.hasPicture || Locked(app) || words.empty() ||
        idle.bottom - idle.top < Scale(window, 330) || idle.right - idle.left < Scale(window, 300)) {
        return layout;
    }
    layout.shown = true;
    layout.words = std::move(words);
    const int padding = Scale(window, 16);
    const int width = std::min<int>(idle.right - idle.left - Scale(window, 48), Scale(window, 520));
    const int left = (idle.left + idle.right - width) / 2;
    HGDIOBJ old = SelectObject(dc, font);
    RECT measured{0, 0, width - padding * 2, 0};
    DrawTextW(dc, layout.words.c_str(), -1, &measured, DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    const int buttonHeight = Scale(window, 32);
    const int height = padding + measured.bottom + Scale(window, 12) + buttonHeight + padding;
    const int bottom = OfferGuide(app, idle) ? idle.bottom - Scale(window, 60) - Scale(window, 16)
                                             : idle.bottom - Scale(window, 24);
    layout.card = RECT{left, bottom - height, left + width, bottom};
    layout.text = RECT{left + padding, layout.card.top + padding, left + width - padding, layout.card.top + padding + measured.bottom};
    const int buttonWidth = std::max(Scale(window, 190),
                                     ui::ButtonWidth(app.controlNetwork, ui::ButtonLook{ui::ButtonKind::Accent, ui::kGlyphSettings},
                                                     app.uiFont) + Scale(window, 24));
    const int helpGap = Scale(window, 8);
    int helpWidth = app.controlNetworkHelp
                        ? ui::ButtonWidth(app.controlNetworkHelp, ui::ButtonLook{ui::ButtonKind::Subtle}, app.uiFont) +
                              Scale(window, 24)
                        : 0;
    if (buttonWidth + helpGap + helpWidth > width - padding * 2) {
        helpWidth = 0;  // too narrow for both: Help > PhonePort support still reaches the page
    }
    const int rowWidth = buttonWidth + (helpWidth ? helpGap + helpWidth : 0);
    const int buttonLeft = (layout.card.left + layout.card.right - rowWidth) / 2;
    const int rowTop = layout.text.bottom + Scale(window, 12);
    layout.button = RECT{buttonLeft, rowTop, buttonLeft + buttonWidth, rowTop + buttonHeight};
    if (helpWidth) {
        layout.help = RECT{layout.button.right + helpGap, rowTop, layout.button.right + helpGap + helpWidth, rowTop + buttonHeight};
    }
    return layout;
}

void PaintUnlock(App& app, HDC dc, const RECT& idle) {
    const UnlockFonts fonts(app.window);
    const UnlockLayout layout = LayoutUnlock(app, dc, fonts, idle);
    if (layout.icon.right > layout.icon.left) {
        const int size = layout.icon.right - layout.icon.left;
        if (HICON icon = IdleIcon(app, size)) {
            DrawIconEx(dc, layout.icon.left, layout.icon.top, icon, size, size, 0, nullptr, DI_NORMAL);
        }
    }
    for (const UnlockLine& line : layout.lines) {
        HGDIOBJ old = SelectObject(dc, line.font);
        SetTextColor(dc, line.color);
        RECT rect = line.rect;
        DrawTextW(dc, line.text.c_str(), -1, &rect, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
    }
}

// Paints everything the child windows do not cover: the strips behind the
// button row and the status bar, and the idle screen where the picture goes.
void PaintIdle(App& app, HDC target, const RECT& client) {
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return;
    }
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    HBRUSH background = CreateSolidBrush(ui::kSurface);
    FillRect(dc, &client, background);
    DeleteObject(background);
    RECT idle = client;
    if (!app.fullscreen) {
        HBRUSH chrome = CreateSolidBrush(ui::kChrome);
        HBRUSH divider = CreateSolidBrush(ui::kDivider);
        const RECT top{client.left, client.top, client.right, client.top + Scale(app.window, kTopBar)};
        const RECT bottom{client.left, client.bottom - Scale(app.window, kStatusBar), client.right, client.bottom};
        FillRect(dc, &top, chrome);
        FillRect(dc, &bottom, chrome);
        const RECT underTop{client.left, top.bottom - 1, client.right, top.bottom};
        const RECT overBottom{client.left, bottom.top, client.right, bottom.top + 1};
        FillRect(dc, &underTop, divider);
        FillRect(dc, &overBottom, divider);
        DeleteObject(chrome);
        DeleteObject(divider);
        idle = RECT{client.left, top.bottom, client.right - GuideWidth(app), bottom.top};
    }
    SetBkMode(dc, TRANSPARENT);
    if (Locked(app)) {
        PaintUnlock(app, dc, idle);
        BitBlt(target, client.left, client.top, width, height, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        return;
    }

    HFONT nameFont = ui::CreateTextFont(app.window, 26, true);
    HFONT statusFont = ui::CreateTextFont(app.window, 13, false);
    HFONT bodyFont = ui::CreateTextFont(app.window, 11, false);
    HFONT smallFont = ui::CreateTextFont(app.window, 9, false);

    const NetworkCard card = LayoutNetworkCard(app, dc, bodyFont, idle);
    const int cardHeight = card.shown ? card.card.bottom - card.card.top + Scale(app.window, 16) : 0;
    if (card.shown) {
        ui::FillRounded(dc, card.card, Scale(app.window, 8), ui::kPanel, ui::kDivider);
        HGDIOBJ old = SelectObject(dc, bodyFont);
        SetTextColor(dc, ui::kWarn);
        RECT text = card.text;
        DrawTextW(dc, card.words.c_str(), -1, &text, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
    }

    const int margin = Scale(app.window, 36);
    RECT area{idle.left + margin,
              idle.top + std::max<LONG>(Scale(app.window, 28), (idle.bottom - idle.top - cardHeight) / 5),
              idle.right - margin, idle.bottom - cardHeight};
    if (area.right - area.left > Scale(app.window, 120)) {
        // The application icon above the name, when the window is tall enough to spare the room.
        const int iconSize = Scale(app.window, 72);
        if (idle.bottom - idle.top - cardHeight > Scale(app.window, 420)) {
            if (IdleIcon(app, iconSize)) {
                area.top -= Scale(app.window, 20);
                DrawIconEx(dc, (area.left + area.right - iconSize) / 2, area.top, app.idleIcon, iconSize, iconSize, 0,
                           nullptr, DI_NORMAL);
                area.top += iconSize + Scale(app.window, 14);
            }
        }
        DrawLine(dc, nameFont, ui::kText, app.settings.serverName, area, Scale(app.window, 6));

        std::wstring status;
        COLORREF statusColor = ui::kGood;
        if (!app.serverOk && !SelfTesting(app)) {
            status = L"The AirPlay service could not start. See the log (Menu › Receiver › Open log folder).";
            statusColor = ui::kBad;
        } else if (!app.videoOk) {
            status = L"Video cannot be shown: no graphics device is available. See the log (Menu › Receiver › Open log folder).";
            statusColor = ui::kBad;
        } else if (app.connections > 0) {
            const std::wstring who = app.client.name.empty() ? L"a device" : Utf8ToWide(app.client.name);
            status = app.mirrorRunning ? L"Connected to " + who + L", waiting for video…"
                                       : L"Connected to " + who + L". Ready to play.";
        } else if (app.addresses.empty() && !SelfTesting(app)) {
            status = L"Waiting for a network connection";
            statusColor = ui::kWarn;
        } else if (network_check::Advise(app.network).notice == network_check::Notice::Hard) {
            status = L"Check this PC’s network settings";
            statusColor = ui::kWarn;
        } else {
            status = L"Ready to mirror";
        }
        DrawLine(dc, statusFont, statusColor, status, area, Scale(app.window, app.notice.empty() ? 26 : 10));
        if (!app.notice.empty()) {
            DrawLine(dc, bodyFont, ui::kWarn, app.notice, area, Scale(app.window, 22));
        }

        if (app.guideOpen && !app.fullscreen) {
            DrawLine(dc, bodyFont, ui::kTextDim,
                     L"Follow the steps on the right to see your iPhone screen here.", area, 0);
        } else {
            DrawLine(dc, bodyFont, ui::kTextDim,
                     L"On your iPhone, iPad or Mac, open Control Center, tap Screen Mirroring and choose “" +
                         app.settings.serverName + L"”.",
                     area, Scale(app.window, 22));

            // With no network the receiver keeps running and joins one when it appears.
            const VideoQuality& quality = FindVideoQuality(app.settings.videoQuality);
            const std::wstring details =
                (app.addresses.empty() ? std::wstring(L"No network yet") : app.addresses) + L"  ·  port " +
                std::to_wstring(app.server.Port()) + L"  ·  up to " + std::to_wstring(quality.width) + L" × " +
                std::to_wstring(quality.height) + L" at " + std::to_wstring(app.settings.maxFps) + L" fps";
            DrawLine(dc, smallFont, ui::kTextFaint, details, area, 0);
        }
    }

    BitBlt(target, client.left, client.top, width, height, dc, 0, 0, SRCCOPY);
    DeleteObject(nameFont);
    DeleteObject(statusFont);
    DeleteObject(bodyFont);
    DeleteObject(smallFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

// ---------------------------------------------------------------------------
// Self test (no Apple device needed): feeds an Annex-B elementary stream
// through the same sink the protocol engine uses.
// ---------------------------------------------------------------------------

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        LOGE("[SELFTEST] cannot open %ls (error %lu)", path.c_str(), GetLastError());
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > MAXDWORD) {
        LOGE("[SELFTEST] invalid file size for %ls (error %lu)", path.c_str(), GetLastError());
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = bytes.empty() ? TRUE : ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!ok || read != bytes.size()) {
        LOGE("[SELFTEST] short read on %ls", path.c_str());
        return false;
    }
    return true;
}

// Splits an Annex-B stream into access units: parameter sets and SEI stay with the picture that follows.
std::vector<std::vector<uint8_t>> SplitAccessUnits(const std::vector<uint8_t>& bytes, bool h265) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < bytes.size(); ++i) {
        if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
            starts.push_back(i > 0 && bytes[i - 1] == 0 ? i - 1 : i);
            i += 2;
        }
    }
    std::vector<std::vector<uint8_t>> units;
    std::vector<uint8_t> current;
    bool currentHasPicture = false;
    for (size_t n = 0; n < starts.size(); ++n) {
        const size_t begin = starts[n];
        const size_t end = n + 1 < starts.size() ? starts[n + 1] : bytes.size();
        const size_t header = begin + (bytes[begin + 2] == 1 ? 3 : 4);
        if (header + 2 >= end) {
            continue;
        }
        bool isPicture;
        bool firstSlice;
        if (h265) {
            const int type = (bytes[header] >> 1) & 0x3F;
            isPicture = type <= 31;
            firstSlice = (bytes[header + 2] & 0x80) != 0;  // first_slice_segment_in_pic_flag
        } else {
            const int type = bytes[header] & 0x1F;
            isPicture = type >= 1 && type <= 5;
            firstSlice = (bytes[header + 1] & 0x80) != 0;  // first_mb_in_slice == 0
        }
        if (currentHasPicture && (!isPicture || firstSlice)) {
            units.push_back(std::move(current));
            current.clear();
            currentHasPicture = false;
        }
        // The decoder expects four-byte start codes at the head of a unit.
        if (current.empty() && bytes[begin + 2] == 1) {
            current.push_back(0);
        }
        current.insert(current.end(), bytes.begin() + static_cast<ptrdiff_t>(begin), bytes.begin() + static_cast<ptrdiff_t>(end));
        currentHasPicture = currentHasPicture || isPicture;
    }
    if (currentHasPicture) {
        units.push_back(std::move(current));
    }
    return units;
}

void RunSelfTest(App& app) {
    if (app.selfTestAudio) {
        const bool ok = app.audio.SelfTestDecoders();
        LOGI("[SELFTEST] audio decoders: %s", ok ? "all opened" : "FAILURE");
    }
    if (app.selfTestTone) {
        app.audio.PushTestTone(1.0, 440.0);
        const double queued = app.audio.BufferedMs();
        Sleep(400);
        // The render thread is the only consumer, so an empty buffer means the device took the samples.
        LOGI("[SELFTEST] audio tone: %.0f ms still queued after the last packet, %.0f ms after a further 400 ms",
             queued, app.audio.BufferedMs());
    }
    if (app.selfTestAudioSwitch) {
        // Muted, so the check makes no sound: it only watches the stream move to the "new" device.
        app.audio.SetGain(0.0);
        app.audio.PushTestTone(0.5, 440.0);
        LOGI("[SELFTEST] simulating a new default playback device");
        app.audio.SimulateDefaultDeviceChange();
        app.audio.PushTestTone(0.8, 440.0);
        Sleep(400);
        LOGI("[SELFTEST] audio after the device change: %.0f ms still queued", app.audio.BufferedMs());
    }
    if (app.selfTestVideo.empty()) {
        return;
    }
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(app.selfTestVideo, bytes)) {
        return;
    }
    const std::wstring& path = app.selfTestVideo;
    const bool h265 = path.size() > 4 && (path.rfind(L".h265") == path.size() - 5 || path.rfind(L".hevc") == path.size() - 5 ||
                                          path.rfind(L".265") == path.size() - 4);
    const auto units = SplitAccessUnits(bytes, h265);
    LOGI("[SELFTEST] %ls: %zu bytes, %zu access units, codec %s", path.c_str(), bytes.size(), units.size(),
         h265 ? "H.265" : "H.264");
    if (units.empty()) {
        return;
    }
    IMediaSink& sink = app.router;
    uint64_t pts = 0;
    while (!app.selfTestStop) {
        // Announce the codec on every pass, as a reconnecting sender would, so the
        // stream recovers after the video pipeline is restarted from the menu.
        sink.OnVideoCodec(h265);
        for (const auto& unit : units) {
            if (app.selfTestStop) {
                break;
            }
            sink.OnVideoData(unit.data(), static_cast<int>(unit.size()), pts);
            ++app.selfTestPushed;
            pts += 33333333ull;
            Sleep(33);
        }
    }
}

bool SelfTestFeeds(const App& app) {
    return app.selfTestAudio || app.selfTestTone || app.selfTestAudioSwitch || !app.selfTestVideo.empty();
}

// What a locked receiver holds back, in launch order: Bluetooth control, the
// AirPlay service, and in a self-test the clip that stands in for a phone.
// A second call comes after the license became active again (a purchase after the trial
// ended while PhonePort was open). StopService disconnected Bluetooth control; this
// restores it the way a launch does: the remembered pairs, and the phone used last
// published for, so the mirroring iPhone does not have to be chosen again.
void StartControl(App& app) {
    const bool again = app.controlStarted;
    app.controlStarted = true;
    if (again) {
        LOGI("[CONTROL] license active again: restoring Bluetooth control as at launch (%s)",
             app.settings.controlPhone.empty() ? "no remembered phone" : "remembered phone and pairs");
    }
    app.control.Start(app.settings.controlPairs, app.settings.controlPhone, app.settings.controlSender,
                      !app.controlPhoneOverride.empty());
}

void StartSelfTestFeed(App& app) {
    if (SelfTestFeeds(app) && !app.selfTestThread.joinable()) {
        app.selfTestThread = std::thread([&app] { RunSelfTest(app); });
    }
}

// Starts what is not running yet, without a restart: at the Store's first answer,
// or when a purchase makes the license active.
void StartService(App& app) {
    if (app.serviceStarted) {
        return;
    }
    app.serviceStarted = true;
    StartControl(app);
    if (!SelfTesting(app)) {
        StartServer(app);
    }
    StartSelfTestFeed(app);
    ApplyNotifications(app);  // a purchase restores notifications as they were saved
}

// The Store says the license stopped being active while the receiver runs (the
// trial ran out): end the session, stop advertising and close Bluetooth.
void StopService(App& app) {
    if (!app.serviceStarted) {
        return;
    }
    app.serviceStarted = false;
    LOGI("[LICENSE] the license is no longer active: stopping AirPlay and Bluetooth control");
    app.control.Invalidate();
    app.control.Disconnect();
    ApplyNotifications(app);  // no control, no notifications: the pipe goes and the store is wiped
    // In a self-test the clip stands in for the phone, so it stops too; StartService
    // starts it again after a simulated purchase.
    if (app.selfTestThread.joinable()) {
        app.selfTestStop = true;
        app.selfTestThread.join();
        app.selfTestStop = false;
    }
    app.server.Stop();
    app.audio.StopPlayback();
    app.video.Reset();
    app.connections = 0;
    app.client = ClientInfo{};
    app.mirrorRunning = false;
    // The session that kept the display awake is gone; a locked receiver must not keep it on.
    SetThreadExecutionState(ES_CONTINUOUS);
    UpdateTitle(app);
}

void RelayoutWindow(App& app);
void SetGuideOpen(App& app, bool open);
GuideState MakeGuideState(const App& app);

int64_t UnixNow() {
    return static_cast<int64_t>(std::time(nullptr));
}

// Decides, before the window exists, whether this run asks the Store at all:
// a packaged run does; --selftest-license simulates the answer; nothing else asks.
void InitLicensing(App& app) {
    auto& licensing = app.licensing;
    if (app.selfTestLicenseGiven && app.selfTestLicense == L"store") {
        // A self-test that asks the real Store, read-only, so a packaged test run shows what
        // the license layer does there without opening the AirPlay listener. Buy stays real.
        if (store_license::HasPackageIdentity()) {
            licensing.asked = true;
            LOGI("[LICENSE] self-test: asking the Microsoft Store for this package's real license");
        } else {
            LOGW("[LICENSE] --selftest-license store needs a packaged run; no licensing in this run");
        }
    } else if (app.selfTestLicenseGiven) {
        licensing.simulated = store_license::ParseSelfTest(app.selfTestLicense, UnixNow());
        if (licensing.simulated) {
            licensing.asked = true;
            LOGI("[LICENSE] self-test: simulating the Store's answer '%ls'", app.selfTestLicense.c_str());
        } else {
            LOGW("[LICENSE] --selftest-license needs trial:<1-365>, preview, expired, overdue, licensed, monthly, lapsed or store; no licensing in this run");
        }
    } else if (!SelfTesting(app) && store_license::HasPackageIdentity()) {
        licensing.asked = true;
        LOGI("[LICENSE] packaged run: asking the Microsoft Store for the license");
    }
    if (licensing.asked && store_license::IsElevated()) {
        licensing.canBuy = false;
        licensing.elevated = true;
        LOGW("[LICENSE] running as administrator: the Microsoft Store does not support purchases from an elevated "
             "app, so Buy PhonePort is hidden");
    }
}

std::wstring PurchaseMessage(store_license::Purchase outcome) {
    switch (outcome) {
    case store_license::Purchase::Succeeded:
        return L"Thank you for buying PhonePort.";
    case store_license::Purchase::AlreadyPurchased:
        return L"This Microsoft account already owns PhonePort.";
    case store_license::Purchase::NotPurchased:
        return L"The purchase was not completed.";
    case store_license::Purchase::NetworkError:
        return L"The Microsoft Store could not be reached. Check the network and try again.";
    case store_license::Purchase::ServerError:
        return L"The Microsoft Store reported a problem. Try again later.";
    case store_license::Purchase::NotListed:
        return L"The Microsoft Store does not list this copy of PhonePort.";
    case store_license::Purchase::Failed:
        break;
    }
    return L"The Microsoft Store purchase could not start. See the log.";
}

// The state store_license::Tracker decided, from a real or simulated answer: the same
// gating for both. `thank`: a real Store answer just unlocked a trial or a locked app.
void ApplyLicense(App& app, const store_license::State& state, bool thank) {
    auto& licensing = app.licensing;
    const store_license::State before = licensing.state;
    const bool first = !licensing.answered;
    licensing.answered = true;
    KillTimer(app.window, kLicenseWaitTimer);
    licensing.state = state;
    if (first || state.kind != before.kind || state.daysLeft != before.daysLeft || state.monthly != before.monthly) {
        LOGI("[LICENSE] %s%s", state.monthly ? "monthly" : store_license::KindName(state.kind),
             state.kind == store_license::Kind::Trial ? (", days left " + std::to_string(state.daysLeft)).c_str() : "");
    }
    if (store_license::AllowsService(state.kind)) {
        StartService(app);
    } else {
        if (first) {
            LOGI("[LICENSE] locked: AirPlay and Bluetooth stay off until PhonePort is bought");
        }
        StopService(app);
    }
    if (thank) {
        Toast(app, L"Thank you for buying PhonePort. It is unlocked.");
    }
    if (Locked(app) && app.guideOpen) {
        SetGuideOpen(app, false);
    } else if (app.guideOpen) {
        app.guide.Update(MakeGuideState(app));
    }
    RelayoutWindow(app);  // the unlock panel and its button come and go
}

// The Store's review page for this product: the way to rate when the in-app dialog cannot
// open (elevated, no Store context, or the dialog failed).
void OpenReviewPage(App& app) {
    LOGI("[RATING] opening the Microsoft Store review page: %ls", rating::kReviewUri);
    const auto result =
        reinterpret_cast<INT_PTR>(ShellExecuteW(app.window, L"open", rating::kReviewUri, nullptr, nullptr, SW_SHOWNORMAL));
    if (result <= 32) {
        LOGW("[RATING] could not open the Microsoft Store review page (ShellExecute %lld)", static_cast<long long>(result));
        Toast(app, L"The Microsoft Store could not be opened. See the log.");
    }
}

// The rating dialog closed. Every answer is the Store's; nothing is asked or given in return.
void OnRatingEvent(App& app, store_license::Rating outcome) {
    switch (outcome) {
    case store_license::Rating::Succeeded:
        LOGI("[RATING] rating: %s", store_license::RatingName(outcome));
        Toast(app, L"Thank you for rating PhonePort.");
        break;
    case store_license::Rating::Canceled:
        LOGI("[RATING] rating: %s", store_license::RatingName(outcome));
        break;
    case store_license::Rating::NetworkError:
    case store_license::Rating::Failed:
        LOGW("[RATING] rating: %s; opening the Store's review page instead", store_license::RatingName(outcome));
        OpenReviewPage(app);
        break;
    }
}

// The Store license layer queued answers and purchase outcomes (WM_APP_LICENSE).
void OnLicenseEvents(App& app) {
    auto& licensing = app.licensing;
    for (const store_license::Event& event : licensing.store.Take()) {
        if (event.type == store_license::Event::Type::Rating) {
            OnRatingEvent(app, event.rating);
        } else if (event.type == store_license::Event::Type::Purchase) {
            LOGI("[LICENSE] purchase: %s", store_license::PurchaseName(event.outcome));
            const bool owned = event.outcome == store_license::Purchase::Succeeded ||
                               event.outcome == store_license::Purchase::AlreadyPurchased;
            const bool monthly = event.plan == store_license::Plan::Monthly;
            // Once the app is free, getting it is no purchase: the license read that follows decides.
            const bool freeLicense = !monthly && !licensing.simulated && store_license::AppIsFree(UnixNow());
            if (monthly && owned) {
                Toast(app, L"Checking your monthly subscription with Microsoft…");
            } else if (monthly && event.outcome == store_license::Purchase::NotListed) {
                Toast(app, L"The monthly plan is unavailable in this Store. No purchase was made.");
            } else if (freeLicense && owned) {
                Toast(app, L"Checking your license with Microsoft…");
            } else {
                Toast(app, PurchaseMessage(event.outcome));
            }
            if (owned && !monthly && !freeLicense) {
                // The license read that follows can still be the old one; the purchase answer wins.
                licensing.tracker.RecordPurchase(true, event.plan);
                LOGI("[LICENSE] purchase confirmed: full for the rest of this run%s",
                     licensing.simulated ? "" : "; the license is read again at 2, 10 and 30 s");
                ApplyLicense(app, licensing.tracker.Current(UnixNow()), false);
            }
        } else {
            const store_license::Kind before = licensing.state.kind;
            if (!event.answer.ok) {
                LOGW("[LICENSE] the Store read failed; keeping %s", licensing.answered ? store_license::KindName(before)
                                                                                    : "full (no answer yet)");
            }
            auto answer = event.answer;
            if (answer.ok && !licensing.simulated && !SelfTesting(app)) {
                store_license::ResolveBase(answer, app.settings.freeDownload);
                const bool bought = answer.fromStore && answer.isActive && !answer.isTrial && !answer.baseUnknown;
                const bool freeDownload = answer.freeBase || (app.settings.freeDownload && !bought);
                if (freeDownload != app.settings.freeDownload) {
                    app.settings.freeDownload = freeDownload;
                    app.settings.Save();
                }
            }
            const bool thank = licensing.answered && store_license::Unlocked(before, answer);
            const int64_t now = UnixNow();
            if (answer.unlimitedTrial && !licensing.simulated) {
                const auto start = store_license::ApplyPreview(answer, app.settings.previewStart, now);
                if (!SelfTesting(app) && start != app.settings.previewStart) {
                    app.settings.previewStart = start;
                    app.settings.Save();
                }
            }
            licensing.tracker.Record(answer);
            const auto current = licensing.tracker.Current(now);
            if (current.monthly && !licensing.state.monthly && licensing.answered) {
                Toast(app, L"Your PhonePort monthly plan is active.");
            }
            ApplyLicense(app, current, thank);
        }
    }
}

// Check preview expiry and monthly renewal once a minute. Legacy timed trials retain their grace period.
void OnLicenseTick(App& app) {
    auto& licensing = app.licensing;
    if (!licensing.answered) {
        return;
    }
    const int64_t now = UnixNow();
    if (licensing.tracker.TakeExpiryCheck(now)) {
        LOGI("[LICENSE] checking expiry or renewal with the Microsoft Store%s",
             licensing.state.kind == store_license::Kind::Inactive ? " whether PhonePort was bought" : "");
        licensing.store.Refresh();
    }
    const store_license::State state = licensing.tracker.Current(now);
    if (state.kind != licensing.state.kind || state.daysLeft != licensing.state.daysLeft || state.monthly != licensing.state.monthly) {
        ApplyLicense(app, state, false);
    }
}

// No answer from the Store in time: fail open, as a paying customer must never be
// locked out by a Store that is slow or unreachable. A later answer still applies.
void OnLicenseWaitEnded(App& app) {
    KillTimer(app.window, kLicenseWaitTimer);
    if (app.licensing.answered) {
        return;
    }
    LOGW("[LICENSE] no answer from the Microsoft Store in %u s; starting as fully licensed", kLicenseWaitMs / 1000);
    ApplyLicense(app, app.licensing.tracker.Current(UnixNow()), false);  // no answer yet: full
}

// New customers buy the monthly plan. Never sell a subscription on a finite base license. Windows may refuse
// to launch an expired trial before the app can check its add-ons. There the app itself is
// the purchase, or, once it is free, the free license that makes the monthly plan possible.
std::optional<store_license::Plan> ChoosePlan(App& app) {
    using store_license::Plan;
    const auto& last = app.licensing.tracker.last;
    if (!last || !last->unlimitedTrial) return Plan::Lifetime;
    const TASKDIALOG_BUTTON choices[] = {
        {101, L"Monthly · US$4.99 per month\nRenews automatically. Cancel in your Microsoft account."},
    };
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = app.window;
    config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = kAppTitle;
    config.pszMainInstruction = L"Keep using PhonePort";
    config.pszContent = app.licensing.state.kind == store_license::Kind::Trial
        ? L"Every feature is included. Your trial ends without a charge. If you buy now, billing starts today. "
          L"Microsoft shows your local price before you pay."
        : L"The plan includes every feature. Microsoft shows your local price before you pay.";
    config.cButtons = ARRAYSIZE(choices);
    config.pButtons = choices;
    config.nDefaultButton = IDCANCEL;
    int selected = IDCANCEL;
    const HRESULT result = TaskDialogIndirect(&config, &selected, nullptr, nullptr);
    if (FAILED(result)) {
        LOGW("[LICENSE] plan dialog failed (0x%08lX)", result);
        Toast(app, L"Could not open purchase options.");
    } else if (selected == 101) {
        return Plan::Monthly;
    }
    return std::nullopt;
}

void BuyApp(App& app) {
    const store_license::Kind kind = app.licensing.state.kind;
    if (kind != store_license::Kind::Trial && kind != store_license::Kind::Inactive) {
        LOGW("[LICENSE] Buy PhonePort ignored: nothing to buy (%s)", store_license::KindName(kind));
        return;
    }
    if (!app.licensing.canBuy) {
        LOGW("[LICENSE] Buy PhonePort ignored: elevated process");
        return;
    }
    const auto plan = ChoosePlan(app);
    // The modal dialog dispatches events, including a license change.
    if (!plan || app.licensing.state.kind == store_license::Kind::Full ||
        (*plan == store_license::Plan::Monthly &&
         (!app.licensing.tracker.last || !app.licensing.tracker.last->unlimitedTrial))) return;
    if (!app.licensing.store.Buy(*plan)) {
        Toast(app, L"The Microsoft Store purchase is already open.");
        return;
    }
    LOGI("[LICENSE] Buy PhonePort: opening the Microsoft Store purchase dialog");
    Toast(app, L"Opening the Microsoft Store…");
}

// Help > Rate PhonePort…: the Store's own rate-and-review dialog, owned by this window, or
// the Store's review page when the dialog is not available. A self-test opens neither.
void RateApp(App& app) {
    auto& licensing = app.licensing;
    if (!RateOffered(app)) {
        LOGW("[RATING] Rate PhonePort ignored: not a Store copy, or locked (%s)",
             store_license::KindName(licensing.state.kind));
        return;
    }
    if (SelfTesting(app)) {
        LOGI("[RATING] self-test: no Store call and no Store page; the rating dialog would open now (fallback %ls)",
             rating::kReviewUri);
        Toast(app, L"Self-test: the Microsoft Store rating dialog would open now.");
        return;
    }
    if (licensing.elevated) {
        LOGI("[RATING] running as administrator: the Store has no in-app rating for an elevated app; using its review page");
        OpenReviewPage(app);
        return;
    }
    switch (licensing.store.Rate()) {
    case store_license::RateStart::Started:
        LOGI("[RATING] Rate PhonePort: opening the Microsoft Store rating dialog");
        Toast(app, L"Opening the Microsoft Store…");
        break;
    case store_license::RateStart::AlreadyOpen:
        Toast(app, L"The Microsoft Store rating is already open.");
        break;
    case store_license::RateStart::Unavailable:
        LOGW("[RATING] the Store's rating dialog is unavailable; opening its review page instead");
        OpenReviewPage(app);
        break;
    }
}

void Shutdown(App& app) {
    if (app.shutDown) {
        return;
    }
    app.shutDown = true;
    app.alive->store(false);
    app.networkMonitor.Stop();
    app.licensing.store.Stop();  // its thread posts to the window, so it goes while the window exists
    app.notifyServer.Stop();     // wakes waiting clients first; a no-op while sharing is off
    app.control.Shutdown();      // also ends the notification reader, if any
    if (app.notifyStore) {
        app.notifyStore->Reset();  // wipes the text before exit
        app.notifyStore.reset();
    }
    app.notifyPanel.Clear();  // and the panel's copy of what it drew
    app.selfTestStop = true;
    if (app.selfTestThread.joinable()) {
        app.selfTestThread.join();
    }
    if (!app.selfTestVideo.empty()) {
        const VideoStats stats = app.video.Stats();
        LOGI("[SELFTEST] video summary: pushed=%d picture=%dx%d codec=%s decoder=%s fps=%.1f bitrate=%.2fMbps",
             app.selfTestPushed.load(), stats.width, stats.height, stats.h265 ? "H.265" : "H.264",
             stats.hardware ? "D3D11" : "FFmpeg", stats.fps, stats.bitrateMbps);
    }
    // The server goes first so no callback reaches a pipeline that is shutting down.
    app.server.Stop();
    // A recording in progress is finished and saved, not thrown away.
    app.recorder.Stop();
    app.video.SetRecorder(nullptr);
    app.audio.SetRecorder(nullptr);
    app.video.Stop();
    app.audio.Stop();
    SetThreadExecutionState(ES_CONTINUOUS);
}

// ---------------------------------------------------------------------------
// Screenshots and recordings
// ---------------------------------------------------------------------------

// Saves the phone's own picture, at the size the phone sent it, not the window.
void TakeScreenshot(App& app) {
    std::vector<uint8_t> rgb;
    int width = 0, height = 0;
    if (!app.hasPicture || !app.video.Frames().CopyLatest(rgb, width, height)) {
        Toast(app, L"Nothing to capture yet. Start Screen Mirroring first.");
        return;
    }
    const std::wstring folder = capture::PicturesFolder(app.captureDir);
    if (folder.empty()) {
        Toast(app, L"The screenshots folder could not be created. See the log.");
        return;
    }
    const std::wstring path = capture::FreePath(folder, capture::TimestampName(), L".png");
    std::wstring error;
    if (!capture::SavePng(path, rgb, width, height, error)) {
        LOGE("[CAPTURE] screenshot not saved to %ls: %ls", path.c_str(), error.c_str());
        Toast(app, L"The screenshot could not be saved. " + error);
        return;
    }
    // An unattended self-test must not replace what the user has on the clipboard.
    const bool copied = !app.selfTestScreenshot && capture::CopyToClipboard(app.window, rgb, width, height);
    LOGI("[CAPTURE] screenshot %dx%d saved to %ls%s", width, height, path.c_str(),
         copied ? " and copied to the clipboard" : "");
    Toast(app, L"Screenshot saved to " + ShortPath(path) + (copied ? L" and copied to the clipboard" : L""));
}

// Windows N editions ship without Media Foundation until the Media Feature Pack
// is installed. The recorder's libraries are loaded on first use, so check for
// them before that use rather than fail inside it.
bool MediaFoundationPresent() {
    static const bool present = [] {
        HMODULE platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE writer = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const bool both = platform && writer;
        if (platform) FreeLibrary(platform);
        if (writer) FreeLibrary(writer);
        return both;
    }();
    return present;
}

void StartRecording(App& app) {
    if (app.recording || app.recorder.Active()) {
        return;
    }
    if (!app.hasPicture) {
        Toast(app, L"Nothing to record yet. Start Screen Mirroring first.");
        return;
    }
    if (!MediaFoundationPresent()) {
        LOGW("[RECORD] Media Foundation is not installed (Windows N edition without the Media Feature Pack)");
        Toast(app, L"Recording needs the Windows Media Feature Pack, which is not installed on this PC.");
        return;
    }
    const std::wstring folder = capture::VideosFolder(app.captureDir);
    if (folder.empty()) {
        Toast(app, L"The recordings folder could not be created. See the log.");
        return;
    }
    const HWND window = app.window;
    const auto notices = app.recorderNotices;
    const auto alive = app.alive;
    // The file gets the frame rate offered to the phone, so each picture it sends has a frame of its own.
    const int fps = app.settings.maxFps;
    const bool started = app.recorder.Start(folder, capture::TimestampName(), fps, [window, notices, alive](const RecorderNotice& notice) {
        // Runs on the recorder's thread; the window thread owns the interface.
        {
            std::lock_guard<std::mutex> lock(notices->mutex);
            notices->items.push_back(notice);
        }
        if (alive->load()) {
            PostMessageW(window, WM_APP_RECORDER, 0, 0);
        }
    });
    if (!started) {
        LOGE("[RECORD] the recorder refused to start");
        Toast(app, L"Recording could not start. See the log.");
        return;
    }
    app.recording = true;
    app.recordStarted = GetTickCount64();
    // A still screen sends no new frames, so begin with the picture that is showing.
    app.video.RecordCurrentPicture();
    LOGI("[RECORD] started in %ls at a constant %d fps", folder.c_str(), fps);
}

void StopRecording(App& app) {
    if (!app.recording) {
        return;
    }
    app.recording = false;
    app.recorder.Stop();  // writes the end of the file; its name arrives as WM_APP_RECORDER
}

void OnRecorderNotice(App& app, const RecorderNotice& notice) {
    switch (notice.event) {
    case RecorderEvent::Started:
        LOGI("[RECORD] writing %ls", notice.path.c_str());
        break;
    case RecorderEvent::Finished:
        LOGI("[RECORD] saved %ls (%.1f s, %llu frames)%s%ls", notice.path.c_str(), notice.seconds,
             static_cast<unsigned long long>(notice.videoFrames), notice.message.empty() ? "" : ": ",
             notice.message.c_str());
        Toast(app, L"Recording saved to " + ShortPath(notice.path));
        break;
    case RecorderEvent::Failed:
        LOGE("[RECORD] failed: %ls", notice.message.c_str());
        app.recording = false;
        Toast(app, L"Recording stopped. " + notice.message);
        break;
    }
}

// ---------------------------------------------------------------------------
// Toolbar, status bar and setup guide
// ---------------------------------------------------------------------------

// The name a phone reports. The end of its id is added only when two phones
// share a name, which is the one case where it helps to tell them apart.
std::wstring PhoneName(const App& app, const ControlPeer& peer) {
    std::wstring name = Utf8ToWide(peer.name);
    if (name.empty()) {
        name = L"iPhone";
    }
    for (const auto& other : app.controlPeers) {
        if (other.token != peer.token && other.name == peer.name) {
            const size_t tail = peer.token.size() > 4 ? peer.token.size() - 4 : 0;
            return name + L" (" + Utf8ToWide(peer.token.substr(tail)) + L")";
        }
    }
    return name;
}

// True while the phone button has nothing to offer but pairing.
bool PhoneButtonPairs(const App& app) {
    const NativeControlState& state = app.controlState;
    return !state.published && !state.ready && state.bound.empty() && app.controlPeers.empty();
}

// The status bar's sentence about an adapter that cannot control a phone, while Bluetooth
// control is idle (nothing published, paired or chosen). Empty otherwise.
std::wstring AdapterNotice(const App& app) {
    return PhoneButtonPairs(app) ? bluetooth_check::StatusText(app.adapter) : std::wstring();
}

ui::ButtonLook LookFor(const App& app, HWND control) {
    ui::ButtonLook look;
    look.kind = ui::ButtonKind::Subtle;
    if (control == app.controlPeer) {
        look.kind = ui::ButtonKind::Plain;
        look.glyph = PhoneButtonPairs(app) ? ui::kGlyphBluetooth : ui::kGlyphPhone;
        look.dot = app.phoneDot;
        look.chevron = !PhoneButtonPairs(app);
        look.alignLeft = true;
    } else if (control == app.controlHome) {
        look.glyph = ui::kGlyphHome;
        look.showLabel = !app.iconOnly;
    } else if (control == app.controlShot) {
        look.glyph = ui::kGlyphCamera;
        look.showLabel = !app.iconOnly;
    } else if (control == app.controlRecord) {
        look.kind = app.recording ? ui::ButtonKind::Record : ui::ButtonKind::Subtle;
        look.glyph = app.recording ? ui::kGlyphStop : ui::kGlyphRecord;
        look.showLabel = !app.iconOnly;
    } else if (control == app.controlFull) {
        look.glyph = app.fullscreen ? ui::kGlyphBackToWindow : ui::kGlyphFullScreen;
        look.showLabel = false;
    } else if (control == app.controlMenu) {
        look.glyph = ui::kGlyphMenu;
        look.showLabel = false;
    } else if (control == app.controlGuideOpen || control == app.controlPlans) {
        look.kind = ui::ButtonKind::Plain;
    } else if (control == app.controlBuy) {
        look.kind = ui::ButtonKind::Accent;
    } else if (control == app.controlNetwork) {
        look.kind = ui::ButtonKind::Accent;
        look.glyph = ui::kGlyphSettings;
    } else if (control == app.controlTrialHelp || control == app.controlNetworkHelp) {
        look.kind = ui::ButtonKind::Subtle;  // a link to the support page
    }
    return look;
}

// The status bar: what Bluetooth control is doing on the left, the recording
// clock and stream details on the right. Its window text is the left part, so
// screen readers and scripts can read it.
void DrawStatus(const App& app, const DRAWITEMSTRUCT& item) {
    const RECT bounds = item.rcItem;
    const int width = bounds.right - bounds.left;
    const int height = bounds.bottom - bounds.top;
    if (width <= 0 || height <= 0) {
        return;
    }
    HDC dc = CreateCompatibleDC(item.hDC);
    HBITMAP bitmap = CreateCompatibleBitmap(item.hDC, width, height);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    const RECT local{0, 0, width, height};
    HBRUSH chrome = CreateSolidBrush(ui::kChrome);
    FillRect(dc, &local, chrome);
    DeleteObject(chrome);
    const RECT line{0, 0, width, 1};
    HBRUSH divider = CreateSolidBrush(ui::kDivider);
    FillRect(dc, &line, divider);
    DeleteObject(divider);
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, app.uiFont);

    const int margin = Scale(app.window, 12);
    int right = width - margin;
    const auto measure = [dc](const std::wstring& text) {
        SIZE size{};
        GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
        return static_cast<int>(size.cx);
    };
    // The trial countdown keeps the far right: short, quiet and never dropped.
    if (!app.statusLicense.empty()) {
        const int licenseWidth = measure(app.statusLicense);
        RECT label{right - licenseWidth, 0, right, height};
        SetTextColor(dc, ui::kTextFaint);
        DrawTextW(dc, app.statusLicense.c_str(), -1, &label, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        right = label.left - Scale(app.window, 18);
    }
    // A muted PC is quiet on purpose; say so here, beside the trial countdown, and say that it is the PC:
    // next to the recording clock a bare "Sound muted" would read as if the recording had no sound.
    if (!app.statusMute.empty()) {
        const int muteWidth = measure(app.statusMute);
        RECT label{right - muteWidth, 0, right, height};
        SetTextColor(dc, ui::kTextDim);
        DrawTextW(dc, app.statusMute.c_str(), -1, &label, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        right = label.left - Scale(app.window, 18);
    }
    const int statusLeft = margin + Scale(app.window, 16);
    const int clockWidth = app.statusClock.empty() ? 0 : measure(app.statusClock);
    // The notification state gives way to the status sentence and the recording clock: it is drawn
    // only in the room they leave, shortened with an ellipsis, or not at all in a narrow window.
    if (!app.statusNotify.empty()) {
        const int gap = Scale(app.window, 18);
        const int room = right - gap - Scale(app.window, 4) - (clockWidth ? clockWidth + Scale(app.window, 24) : 0) -
                         statusLeft - measure(app.lastControlStatus);
        const int wanted = measure(app.statusNotify);
        if (room >= std::min(wanted, Scale(app.window, 120))) {
            RECT label{right - std::min(wanted, room), 0, right, height};
            SetTextColor(dc, app.statusNotifyWarn ? ui::kWarn : ui::kTextDim);
            DrawTextW(dc, app.statusNotify.c_str(), -1, &label,
                      DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            right = label.left - gap;
        }
    }
    // The details give way before the status does: they lose parts from the right until the
    // status sentence fits beside them, and go altogether in a window too narrow for that.
    const int detailRoom = right - Scale(app.window, 14) - (clockWidth ? clockWidth + Scale(app.window, 24) : 0) -
                           statusLeft - measure(app.lastControlStatus);
    std::wstring details = app.statusDetail;
    while (!details.empty() && measure(details) > detailRoom) {
        const size_t cut = details.rfind(kDetailSeparator);
        details = cut == std::wstring::npos ? std::wstring() : details.substr(0, cut);
    }
    if (!details.empty()) {
        RECT detail{right - measure(details), 0, right, height};
        SetTextColor(dc, ui::kTextDim);
        DrawTextW(dc, details.c_str(), -1, &detail, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        right = detail.left - Scale(app.window, 14);
    }
    if (clockWidth) {
        // Never dropped for lack of room: it is the only sign that a recording is running.
        SIZE size{clockWidth, 0};
        RECT clock{right - size.cx, 0, right, height};
        SetTextColor(dc, ui::kText);
        DrawTextW(dc, app.statusClock.c_str(), -1, &clock, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        ui::FillCircle(dc, clock.left - Scale(app.window, 10), height / 2, Scale(app.window, 4), ui::kRecord);
        right = clock.left - Scale(app.window, 24);
    }

    const bool toast = GetTickCount64() < app.toastUntil;
    const NativeControlState& state = app.controlState;
    const bool rateLine = app.lastControlStatus == kRateNudgeText;  // not Bluetooth news: no Bluetooth colour
    const bool link = StatusLinkUp(app);  // the "Phone connected" line: drawn as a link
    const COLORREF dot = toast || rateLine ? ui::kAccent
                         : link ? ui::kGood
                         : state.focused ? ui::kAccent
                         : (state.ready && app.hasPicture) ? ui::kGood  // green only while that phone is on screen
                         : (!state.bound.empty() || state.published || !app.controlPeers.empty()) ? ui::kWarn
                         : !AdapterNotice(app).empty() ? ui::kWarn
                         : ui::kTextOff;
    int left = margin;
    ui::FillCircle(dc, left + Scale(app.window, 4), height / 2, Scale(app.window, 4), dot);
    left += Scale(app.window, 16);
    RECT text{left, 0, std::max(left, right), height};
    HFONT underlined = nullptr;
    if (link) {
        LOGFONTW font{};
        if (GetObjectW(app.uiFont, sizeof(font), &font) == sizeof(font)) {
            font.lfUnderline = TRUE;
            underlined = CreateFontIndirectW(&font);
        }
        if (underlined) {
            SelectObject(dc, underlined);
        }
    }
    SetTextColor(dc, link ? ui::kAccent : toast ? ui::kText : ui::kTextDim);
    DrawTextW(dc, app.lastControlStatus.c_str(), -1, &text,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (underlined) {
        SelectObject(dc, app.uiFont);
        DeleteObject(underlined);
    }

    BitBlt(item.hDC, bounds.left, bounds.top, width, height, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

GuideState MakeGuideState(const App& app) {
    const NativeControlState& state = app.controlState;
    GuideState guide;
    guide.receiverName = app.settings.serverName;
    guide.addresses = app.addresses;
    guide.mirroring = app.hasPicture;
    guide.mirrorDevice = Utf8ToWide(app.client.name);
    guide.pairingOpen = state.published && app.controlPeers.empty();
    for (const auto& peer : app.controlPeers) {
        const std::wstring label = PhoneName(app, peer);
        if (peer.token == state.bound) {
            guide.boundPhone = label;
        }
        guide.phones.push_back(peer.elsewhere ? label + L" (a different iPhone)" : label);
    }
    guide.chosen = !state.bound.empty();
    guide.ready = state.ready;
    guide.waiting = state.waiting;
    guide.bluetoothStatus = state.ready ? std::wstring() : Utf8ToWide(state.message);
    if (app.licensing.state.kind == store_license::Kind::Trial) {
        const int days = app.licensing.state.daysLeft;
        const std::wstring left = days < 0    ? L"This is a free trial."
                                  : days == 0 ? L"This is a free trial, and today is its last day."
                                  : L"This is a free trial with " + std::to_wstring(days) +
                                        (days == 1 ? L" day left." : L" days left.");
        guide.terms = left;
        if (app.licensing.canBuy) {
            guide.terms += app.licensing.tracker.last && app.licensing.tracker.last->unlimitedTrial
                ? L" No automatic charge. Select View plan to continue after it."
                : L" To buy PhonePort, open Menu › Help › Buy PhonePort.";
        }
    }
    guide.adapterProblem = bluetooth_check::GuideText(app.adapter);
    const network_check::Advice advice = network_check::Advise(app.network);
    guide.networkNote = NetworkNotice(app);
    guide.networkBlocking = advice.notice == network_check::Notice::Hard;
    guide.packaged = app.packaged;
    guide.firewallReady = advice.firewallReady;
    return guide;
}

void LayoutControls(App& app, int width, int height) {
    if (!app.controlPeer) {
        return;
    }
    const HWND window = app.window;
    const bool chrome = !app.fullscreen;
    const int top = chrome ? Scale(window, kTopBar) : 0;
    const int status = chrome ? Scale(window, kStatusBar) : 0;
    const int guide = GuideWidth(app);
    const int videoWidth = std::max(1, width - guide);
    const int videoHeight = std::max(1, height - top - status);
    for (HWND control : {app.controlPeer, app.controlHome, app.controlShot, app.controlRecord, app.controlFull,
                         app.controlMenu, app.controlStatus}) {
        ShowWindow(control, chrome ? SW_SHOWNA : SW_HIDE);
    }
    if (chrome) {
        const int margin = Scale(window, 10), gap = Scale(window, 6), button = Scale(window, 32), icon = Scale(window, 36);
        const int y = (top - button) / 2;
        // The right-hand buttons carry labels while there is room; a narrow
        // window keeps their icons, and the labels move to the tooltips.
        app.iconOnly = false;
        const int homeWide = ui::ButtonWidth(app.controlHome, LookFor(app, app.controlHome), app.uiFont);
        const int shotWide = ui::ButtonWidth(app.controlShot, LookFor(app, app.controlShot), app.uiFont);
        const int recordWide = std::max(ui::ButtonWidth(app.controlRecord, LookFor(app, app.controlRecord), app.uiFont),
                                        Scale(window, 84));
        const int fixed = margin * 2 + icon * 2 + gap * 5;
        app.iconOnly = width < fixed + homeWide + shotWide + recordWide + Scale(window, 170);
        const int home = app.iconOnly ? icon : homeWide;
        const int shot = app.iconOnly ? icon : shotWide;
        const int record = app.iconOnly ? icon : recordWide;
        int x = width - margin - icon;
        MoveWindow(app.controlMenu, x, y, icon, button, TRUE);
        x -= gap + icon;
        MoveWindow(app.controlFull, x, y, icon, button, TRUE);
        x -= gap + record;
        MoveWindow(app.controlRecord, x, y, record, button, TRUE);
        x -= gap + shot;
        MoveWindow(app.controlShot, x, y, shot, button, TRUE);
        x -= gap + home;
        MoveWindow(app.controlHome, x, y, home, button, TRUE);
        const int room = std::max(Scale(window, 90), x - gap - margin);
        const int wanted = ui::ButtonWidth(app.controlPeer, LookFor(app, app.controlPeer), app.uiFont) + Scale(window, 14);
        MoveWindow(app.controlPeer, margin, y, std::min(room, std::clamp(wanted, Scale(window, 150), Scale(window, 300))),
                   button, TRUE);
        int plansWidth = 0;
        if (app.controlPlans && app.licensing.canBuy && app.licensing.state.kind == store_license::Kind::Trial &&
            app.licensing.tracker.last && app.licensing.tracker.last->unlimitedTrial) {
            plansWidth = ui::ButtonWidth(app.controlPlans, LookFor(app, app.controlPlans), app.uiFont);
            MoveWindow(app.controlPlans, width - plansWidth, height - status, plansWidth, status, TRUE);
        }
        MoveWindow(app.controlStatus, 0, height - status, width - plansWidth, status, TRUE);
        if (app.controlPlans) ShowWindow(app.controlPlans, plansWidth ? SW_SHOWNA : SW_HIDE);
    } else if (app.controlPlans) {
        ShowWindow(app.controlPlans, SW_HIDE);
    }
    if (app.videoWindow) {
        MoveWindow(app.videoWindow, 0, top, videoWidth, videoHeight, FALSE);
        app.video.NotifyResize();
    }
    // One side column: the guide while it is open, else the notification panel.
    const bool guideShown = guide && app.guideOpen;
    const bool notifyShown = guide && !guideShown && NotifyPanelShown(app);
    if (HWND panel = app.guide.Window()) {
        if (guideShown) {
            MoveWindow(panel, width - guide, top, guide, videoHeight, TRUE);
        }
        ShowWindow(panel, guideShown ? SW_SHOWNA : SW_HIDE);
    }
    if (HWND panel = app.notifyPanel.Window()) {
        if (notifyShown) {
            MoveWindow(panel, width - guide, top, guide, videoHeight, TRUE);
        }
        ShowWindow(panel, notifyShown ? SW_SHOWNA : SW_HIDE);
    }
    // A locked receiver shows the unlock panel's buttons where the picture would be: Buy (not
    // when elevated: the Store does not sell to an elevated app) and the support link.
    if (app.controlBuy || app.controlTrialHelp) {
        const bool panel = Locked(app) && !app.hasPicture;
        const bool unlock = panel && app.controlBuy != nullptr && app.licensing.canBuy;
        if (panel) {
            RECT client{0, 0, width, height};
            HDC dc = GetDC(window);
            const UnlockFonts fonts(window);
            const UnlockLayout layout = LayoutUnlock(app, dc, fonts, IdleArea(app, client));
            ReleaseDC(window, dc);
            if (unlock) {
                MoveWindow(app.controlBuy, layout.buy.left, layout.buy.top, layout.buy.right - layout.buy.left,
                           layout.buy.bottom - layout.buy.top, TRUE);
            }
            if (app.controlTrialHelp) {
                MoveWindow(app.controlTrialHelp, layout.help.left, layout.help.top, layout.help.right - layout.help.left,
                           layout.help.bottom - layout.help.top, TRUE);
            }
        }
        if (app.controlBuy) {
            ShowWindow(app.controlBuy, unlock ? SW_SHOWNA : SW_HIDE);
        }
        if (app.controlTrialHelp) {
            ShowWindow(app.controlTrialHelp, panel ? SW_SHOWNA : SW_HIDE);
        }
    }
    RECT client{0, 0, width, height};
    const RECT idle = IdleArea(app, client);
    if (app.controlNetwork) {
        HDC dc = GetDC(window);
        HFONT font = ui::CreateTextFont(window, 11, false);  // the idle screen's body text
        const NetworkCard card = LayoutNetworkCard(app, dc, font, idle);
        DeleteObject(font);
        ReleaseDC(window, dc);
        const bool help = card.shown && card.help.right > card.help.left;
        if (card.shown) {
            MoveWindow(app.controlNetwork, card.button.left, card.button.top, card.button.right - card.button.left,
                       card.button.bottom - card.button.top, TRUE);
        }
        if (help) {
            MoveWindow(app.controlNetworkHelp, card.help.left, card.help.top, card.help.right - card.help.left,
                       card.help.bottom - card.help.top, TRUE);
        }
        ShowWindow(app.controlNetwork, card.shown ? SW_SHOWNA : SW_HIDE);
        if (app.controlNetworkHelp) {
            ShowWindow(app.controlNetworkHelp, help ? SW_SHOWNA : SW_HIDE);
        }
    }
    // On the idle screen, with the guide closed, offer it.
    const bool offerGuide = chrome && OfferGuide(app, idle);
    if (offerGuide) {
        const int wide = ui::ButtonWidth(app.controlGuideOpen, LookFor(app, app.controlGuideOpen), app.uiFont) + Scale(window, 16);
        MoveWindow(app.controlGuideOpen, (videoWidth - wide) / 2, top + videoHeight - Scale(window, 60), wide,
                   Scale(window, 32), TRUE);
    }
    ShowWindow(app.controlGuideOpen, offerGuide ? SW_SHOWNA : SW_HIDE);
}

void RelayoutWindow(App& app) {
    RECT client{};
    GetClientRect(app.window, &client);
    LayoutControls(app, client.right, client.bottom);
    InvalidateRect(app.window, nullptr, FALSE);
}

void UpdateControlUi(App& app);

// Schedules a background read of Windows network types and firewall rules so COM/NLM
// and firewall rule enumeration never stall the UI thread.
void RefreshNetwork(App& app, bool readFirewall) {
    const ULONGLONG tick = GetTickCount64();
    app.networkReadAt = tick;
    readFirewall = readFirewall || app.firewallReadAt == 0 || tick - app.firewallReadAt >= kFirewallPollMs;
    if (readFirewall) {
        app.firewallReadAt = tick;
    }
    app.networkMonitor.Trigger(readFirewall);
}

void ApplyNetworkResult(App& app, network_check::Result now) {
    app.networkRead = now;
    if (app.selfTestNetworkGiven && network_check::ValidSelfTest(app.selfTestNetwork)) {
        now = network_check::Simulate(now, app.selfTestNetwork);
    }
    if (now == app.network) {
        return;
    }
    const network_check::Advice advice = network_check::Advise(now);
    LOGI("[NET] network type: %ls%ls", now.Describe().c_str(),
         advice.notice == network_check::Notice::Hard ? L" (iPhones there cannot find this PC)"
         : advice.notice == network_check::Notice::Conditional ? L" (a public network may hide this PC)" : L"");
    app.network = std::move(now);
    if (app.guideOpen) {
        app.guide.Update(MakeGuideState(app));
    }
    RelayoutWindow(app);
}

// Launch check of the Bluetooth adapter, on a thread of its own: the answer can take a
// moment and the window must not wait for it. --selftest-bluetooth answers at once.
void CheckAdapter(App& app) {
    KillTimer(app.window, kAdapterTimer);
    // --selftest-bluetooth probe runs the real, read-only check in a self-test.
    const bool probe = app.selfTestBluetoothGiven && app.selfTestBluetooth == L"probe";
    if (app.selfTestBluetoothGiven && !probe) {
        if (const auto simulated = bluetooth_check::ParseSelfTest(app.selfTestBluetooth)) {
            LOGI("[SELFTEST] simulating the Bluetooth adapter check: %s", bluetooth_check::Name(*simulated));
            PostMessageW(app.window, WM_APP_ADAPTER, static_cast<WPARAM>(*simulated), 0);
        }
        return;
    }
    if (SelfTesting(app) && !probe) {
        return;  // self-tests do not ask the adapter unless told what it says
    }
    const HWND window = app.window;
    const auto alive = app.alive;
    // Detached: it touches nothing but the window handle and shutdown flag, and a Bluetooth
    // stack that never answers must not hold up closing PhonePort.
    std::thread([window, alive] {
        const bluetooth_check::Adapter result = bluetooth_check::Probe();
        if (!alive->load()) {
            return;
        }
        if (!PostMessageW(window, WM_APP_ADAPTER, static_cast<WPARAM>(result), 0)) {
            LOGW("[BT] adapter check result could not reach the window (error %lu)", GetLastError());
        }
    }).detach();
}

void OnAdapterChecked(App& app, WPARAM value) {
    if (value > static_cast<WPARAM>(bluetooth_check::Adapter::NoPeripheral)) {
        return;  // a message in this range can come from any program
    }
    app.adapter = static_cast<bluetooth_check::Adapter>(value);
    LOGI("[BT] adapter at launch: %s", bluetooth_check::Name(app.adapter));
    UpdateControlUi(app);
    if (app.guideOpen) {
        app.guide.Update(MakeGuideState(app));
    }
}

// When the side column (setup guide or notification panel) opens or closes, the window grows to
// make room rather than squeezing the picture, and gives the room back on close. Switching the
// column from one panel to the other keeps the size.
void ResizeForSide(App& app, bool wasOpen) {
    const bool open = SideOpen(app);
    if (open == wasOpen) {
        return;
    }
    app.sideWidened = false;
    if (!app.fullscreen && !IsZoomed(app.window) && !IsIconic(app.window)) {
        RECT bounds{};
        GetWindowRect(app.window, &bounds);
        MONITORINFO monitor{sizeof(MONITORINFO)};
        GetMonitorInfoW(MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST), &monitor);
        const int workWidth = monitor.rcWork.right - monitor.rcWork.left;
        const int workHeight = monitor.rcWork.bottom - monitor.rcWork.top;
        const int panel = Guide::Width(app.window);
        int width = bounds.right - bounds.left + (open ? panel : -panel);
        int height = std::min<int>(bounds.bottom - bounds.top, workHeight);
        if (open) {
            height = std::max(height, std::min(workHeight, Scale(app.window, 680)));
        }
        width = ClampSafe(width, Scale(app.window, kMinClientWidth), workWidth);
        const int left = ClampSafe(bounds.left, monitor.rcWork.left, monitor.rcWork.right - width);
        const int top = ClampSafe(bounds.top, monitor.rcWork.top, monitor.rcWork.bottom - height);
        SetWindowPos(app.window, nullptr, left, top, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        app.sideWidened = open;
    }
}

// Opens or closes the setup guide beside the picture. While it is open it takes the side column
// from the notification panel, which comes back when the guide closes.
void SetGuideOpen(App& app, bool open) {
    if (app.guideOpen == open) {
        return;
    }
    const bool wasSide = SideOpen(app);
    app.guideOpen = open;
    if (!open && !app.settings.setupGuideSeen) {
        app.settings.setupGuideSeen = true;
        app.settings.Save();
    }
    ResizeForSide(app, wasSide);
    if (open) {
        app.guide.Update(MakeGuideState(app), true);
    }
    RefreshNotifyPanel(app);
    RelayoutWindow(app);
}

// Shows or hides the notification panel (View > Notifications panel, its close button, or turning
// Show iPhone notifications on). Showing it closes the setup guide, which shares the column.
void SetNotifyPanelOpen(App& app, bool open) {
    if (open && !app.notifyStore) {
        return;  // nothing to show while notifications are off
    }
    const bool wasShown = NotifyPanelShown(app);
    app.notifyPanelOpen = open;
    if (open && app.guideOpen) {
        SetGuideOpen(app, false);  // the panel takes the column; the window keeps its size
    } else {
        const bool wasSide = wasShown || app.guideOpen;
        ResizeForSide(app, wasSide);
        RefreshNotifyPanel(app);
        RelayoutWindow(app);
    }
    if (wasShown != NotifyPanelShown(app)) {
        LOGI("[NOTIFY] notification panel %s", NotifyPanelShown(app) ? "shown" : "hidden");
    }
}

// The application menu as a popup. `anchor` is the button it drops from, or
// null to open at `point` (a right-click).
void ShowAppMenu(App& app, HWND anchor, POINT point) {
    // Reuse the menu's submenus so there is one definition of every command.
    HMENU popup = CreatePopupMenu();
    wchar_t label[64];
    const int count = GetMenuItemCount(app.menu);
    for (int i = 0; i < count; ++i) {
        GetMenuStringW(app.menu, static_cast<UINT>(i), label, ARRAYSIZE(label), MF_BYPOSITION);
        AppendMenuW(popup, MF_POPUP, reinterpret_cast<UINT_PTR>(GetSubMenu(app.menu, i)), label);
    }
    SyncMenu(app);
    SetCursorHidden(app, false);
    UINT flags = TPM_RIGHTBUTTON;
    if (anchor) {
        RECT rect{};
        GetWindowRect(anchor, &rect);
        point = POINT{rect.right, rect.bottom + Scale(app.window, 2)};
        flags |= TPM_RIGHTALIGN | TPM_TOPALIGN;
    }
    TrackPopupMenu(popup, flags, point.x, point.y, 0, app.window, nullptr);
    // Detach the shared submenus before destroying the wrapper.
    for (int i = count - 1; i >= 0; --i) {
        RemoveMenu(popup, static_cast<UINT>(i), MF_BYPOSITION);
    }
    DestroyMenu(popup);
}

// Writes one line per menu item, as the menu would show it now.
// `greyed`: the submenu that holds these items is greyed, so they cannot be chosen either.
void LogMenu(HMENU menu, const std::wstring& path, bool greyed = false) {
    const int count = GetMenuItemCount(menu);
    for (int i = 0; i < count; ++i) {
        wchar_t label[128] = L"";
        MENUITEMINFOW info{sizeof(MENUITEMINFOW)};
        info.fMask = MIIM_STRING | MIIM_STATE | MIIM_SUBMENU | MIIM_FTYPE | MIIM_ID;
        info.dwTypeData = label;
        info.cch = ARRAYSIZE(label);
        if (!GetMenuItemInfoW(menu, static_cast<UINT>(i), TRUE, &info) || (info.fType & MFT_SEPARATOR)) {
            continue;
        }
        std::wstring name = label;
        // An app in Notification apps is named by the phone: the log gets its position, not its name.
        if (!info.hSubMenu && info.wID >= IDM_NOTIFICATION_APP_FIRST &&
            info.wID < IDM_NOTIFICATION_APP_FIRST + IDM_NOTIFICATION_APP_COUNT) {
            name = L"app " + std::to_wstring(info.wID - IDM_NOTIFICATION_APP_FIRST + 1);
        }
        name.erase(std::remove(name.begin(), name.end(), L'&'), name.end());
        std::replace(name.begin(), name.end(), L'\t', L' ');
        const std::wstring full = path.empty() ? name : path + L" > " + name;
        if (info.hSubMenu) {
            LogMenu(info.hSubMenu, full, greyed || (info.fState & MFS_GRAYED) != 0);
        } else {
            LOGI("[SELFTEST] menu: %ls | id=%u%s%s", full.c_str(), info.wID, (info.fState & MFS_CHECKED) ? " | checked" : "",
                 greyed || (info.fState & MFS_GRAYED) ? " | grey" : "");
        }
    }
}

// Phones to choose from, then pairing and disconnecting.
void ShowPhoneMenu(App& app) {
    const NativeControlState& state = app.controlState;
    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < app.controlPeers.size() && kPeerFirst + static_cast<int>(i) <= kPeerLast; ++i) {
        const UINT checked = app.controlPeers[i].token == state.bound ? MF_CHECKED : MF_UNCHECKED;
        // A phone chosen for another mirror stays selectable: an iPhone's AirPlay identity
        // can change, and the user may be correcting an earlier choice.
        const std::wstring name = PhoneName(app, app.controlPeers[i]) +
                                  (app.controlPeers[i].elsewhere ? L"  (a different iPhone)" : L"");
        AppendMenuW(menu, MF_STRING | checked, static_cast<UINT_PTR>(kPeerFirst) + i, name.c_str());
    }
    if (app.controlPeers.empty()) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0,
                    state.published ? L"Waiting for an iPhone to pair…" : L"No iPhone is paired");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (state.ready ? MF_GRAYED : MF_ENABLED), kPairControl, L"Pair Bluetooth");
    AppendMenuW(menu, MF_STRING | (state.published || state.ready ? MF_ENABLED : MF_GRAYED), kDisconnectControl,
                L"Disconnect");
    RECT rect{};
    GetWindowRect(app.controlPeer, &rect);
    TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN, rect.left, rect.bottom + Scale(app.window, 2), 0, app.window, nullptr);
    DestroyMenu(menu);
}

// ---------------------------------------------------------------------------
// Window procedures
// ---------------------------------------------------------------------------

// Opens a folder in Explorer or a Settings page. A self-test driven with --selftest-menu
// writes the target to the log instead, so an agent can check it without a window opening.
void OpenShell(App& app, const wchar_t* what, const std::wstring& target) {
    if (app.selfTestMenu && SelfTesting(app)) {
        LOGI("[SELFTEST] would open the %ls: %ls", what, target.c_str());
        return;
    }
    LOGI("[UI] opening the %ls: %ls", what, target.c_str());
    const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(app.window, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (result <= 32) {
        LOGW("[UI] could not open the %ls (ShellExecute %lld)", what, static_cast<long long>(result));
        Toast(app, L"That could not be opened. See the log.");
    }
}

// Whether `point`, in the main window's client coordinates, is on the visible status bar. The
// status bar is a static without SS_NOTIFY, so its clicks and cursor arrive at the main window.
bool OnStatusBar(const App& app, POINT point) {
    if (!app.controlStatus || !IsWindowVisible(app.controlStatus)) {
        return false;
    }
    RECT bar{};
    GetWindowRect(app.controlStatus, &bar);
    MapWindowPoints(nullptr, app.window, reinterpret_cast<POINT*>(&bar), 2);
    return PtInRect(&bar, point) != FALSE;
}

// The same, while the status bar is the "Phone connected" link.
bool OnStatusLink(const App& app, POINT point) {
    return StatusLinkUp(app) && OnStatusBar(app, point);
}

// A help link the person clicked: the support page at `step`'s section (HelpLink).
void OpenHelpLink(App& app, const wchar_t* step) {
    LOGI("[HELP] the person clicked the support link for step %ls", step);
    OpenShell(app, L"support page", HelpLink(step));
}

// The person chose "Open <app> on the iPhone" on a notification. The phone opens the app the way a
// person with a keyboard would: Home, Search, its name, Enter. Nothing is sent unless the selected
// iPhone is visibly mirroring, and a step is dropped when control has left the picture.
std::wstring NormalizeNfc(const std::wstring& input);

// The app's name is notification text: its copies are zeroed, not only freed.
void WipeWideText(std::wstring& s) {
    if (s.capacity()) {
        s.resize(s.capacity());
        SecureZeroMemory(&s[0], s.size() * sizeof(wchar_t));
    }
    s.clear();
}

void StopOpenApp(App& app) {
    KillTimer(app.window, kOpenAppTimer);
    app.openAppStep = 0;
    app.openAppPolls = 0;
    notify::WipeText(app.openAppText);
    app.openAppBound.clear();
}

void StartOpenApp(App& app) {
    StopOpenApp(app);
    std::wstring name = app.notifyPanel.SelectedApp();
    if (name.empty()) {
        return;
    }
    std::wstring normalized = NormalizeNfc(name);
    WipeWideText(name);
    // A name is one line of Search text. A tab or a line break in it would press Tab or Return
    // on the phone in the middle of the name, so such a name is refused.
    const bool control = std::any_of(normalized.begin(), normalized.end(), [](wchar_t ch) { return ch < 0x20 || ch == 0x7F; });
    auto typed = TypableText(normalized);
    WipeWideText(normalized);
    if (control || typed.tooLong || !typed.Ok()) {
        notify::WipeText(typed.text);
        app.control.NotifyInputError("This app's name has characters PhonePort cannot type. Open it on the phone picture.");
        return;
    }
    app.controlDragging = false;
    if (GetCapture() == app.videoWindow) ReleaseCapture();
    app.control.Invalidate();  // an explicit action replaces older queued input, as Home does
    SetFocus(app.videoWindow);
    app.control.Focus(true);
    if (!app.control.State().focused) {
        notify::WipeText(typed.text);
        app.control.RejectInput("Opening an app is available while the selected iPhone is visibly mirroring.");
        return;
    }
    LOGI("[NOTIFY] opening an app on the iPhone from the panel (name not logged)");
    app.openAppText = std::move(typed.text);
    app.openAppBound = app.control.State().bound;
    app.control.Submit(ControlKind::Home);
    app.openAppStep = 1;
    SetTimer(app.window, kOpenAppTimer, kOpenAppSearchMs, nullptr);
}

void OnOpenAppTimer(App& app) {
    KillTimer(app.window, kOpenAppTimer);
    if (app.openAppStep == 0) {
        return;
    }
    const NativeControlState state = app.control.State();
    // The rest of the sequence goes only to the phone it was started for, while control is on
    // and notifications are still shown.
    if (!state.focused || state.bound != app.openAppBound || !app.notifyStore) {
        LOGI("[NOTIFY] opening an app stopped at step %d: control left the picture, the phone changed or notifications are off",
             app.openAppStep);
        StopOpenApp(app);
        return;
    }
    if (state.busy) {
        if (++app.openAppPolls > kOpenAppMaxPolls) {
            LOGI("[NOTIFY] opening an app stopped at step %d: input was still being sent after 15 s", app.openAppStep);
            StopOpenApp(app);
            return;
        }
        SetTimer(app.window, kOpenAppTimer, kOpenAppPollMs, nullptr);
        return;
    }
    if (app.openAppPolls > 0) {
        app.openAppPolls = 0;
        SetTimer(app.window, kOpenAppTimer, kOpenAppSettleMs, nullptr);
        return;
    }
    switch (app.openAppStep) {
    case 1:
        app.control.Submit(ControlKind::Key, 0, 0, keys::kSpace, keys::kCommand);  // Search
        app.openAppStep = 2;
        SetTimer(app.window, kOpenAppTimer, kOpenAppTypeMs, nullptr);
        break;
    case 2:
        app.control.SubmitText(app.openAppText);
        notify::WipeText(app.openAppText);  // the queue has its own copy
        app.openAppStep = 3;
        SetTimer(app.window, kOpenAppTimer, kOpenAppEnterMs, nullptr);
        break;
    default:
        app.control.Submit(ControlKind::Key, 0, 0, keys::kEnter, 0);
        StopOpenApp(app);
        break;
    }
}

void OnCommand(App& app, UINT id) {
    // Bluetooth control is not running while the Store license is inactive (or, for a
    // few seconds at launch, not yet known), so pairing, choosing and Home wait.
    // The guide's Pair button arrives here too. Every other run has it from launch.
    const bool bluetooth = id == static_cast<UINT>(kPairControl) || id == static_cast<UINT>(kPeerControl) ||
                           id == static_cast<UINT>(kBindControl) || id == static_cast<UINT>(kDisconnectControl) ||
                           id == static_cast<UINT>(kHomeControl) || id == static_cast<UINT>(kNotifyPanelOpenControl) ||
                           (id >= static_cast<UINT>(kPeerFirst) && id <= static_cast<UINT>(kPeerLast));
    if (bluetooth && !app.serviceStarted) {
        LOGI("[LICENSE] Bluetooth command %u refused: Bluetooth control is not running", id);
        Toast(app, Locked(app) ? L"Bluetooth control is off until PhonePort is bought."
                               : L"Bluetooth control is starting. Try again in a moment.");
        return;
    }
    if(id==kHomeControl){
        app.controlDragging=false;if(GetCapture()==app.videoWindow)ReleaseCapture();
        app.control.Invalidate(); // the explicit global action replaces older queued input
        SetFocus(app.videoWindow);app.control.Focus(true);
        if(app.control.State().focused)app.control.Submit(ControlKind::Home);
        else app.control.RejectInput("Home is available while the selected iPhone is visibly mirroring.");
        return;
    }
    if (id==kPairControl || (id==kPeerControl && PhoneButtonPairs(app))) {
        // A beginner can reach pairing from the toolbar after closing the guide.
        if (!app.settings.setupControlled && !app.guideOpen) SetGuideOpen(app, true);
        app.control.Pair();
        return;
    }
    if (id==kPeerControl) {
        ShowPhoneMenu(app);
        return;
    }
    if (id>=static_cast<UINT>(kPeerFirst) && id<=static_cast<UINT>(kPeerLast)) {
        const size_t index=id-kPeerFirst;
        if(index<app.controlPeers.size()) app.control.Bind(app.controlPeers[index].token);
        return;
    }
    if (id==kDisconnectControl) { app.control.Disconnect(); return; }
    if (id==kBindControl) {
        // Kept for scripts that post it: connect the only phone, or reconnect the chosen one.
        if(app.controlPeers.size()==1) app.control.Bind(app.controlPeers[0].token);
        else for(const auto& peer:app.controlPeers) if(peer.token==app.controlState.bound) app.control.Bind(peer.token);
        return;
    }
    // A click on one of these buttons moved the keyboard off the phone. If the
    // user was controlling it a moment ago, hand it back when the command is done.
    const bool resume = app.hasPicture && GetTickCount64() - app.lastFocusedTick < 1500;
    const auto resumeControl = [&] { if (resume && !app.fullscreen) SetFocus(app.videoWindow); };
    if (id==kShotControl || id==IDM_SCREENSHOT) { TakeScreenshot(app); resumeControl(); return; }
    if (id==kRecordControl || id==IDM_RECORD) {
        if (app.recording) StopRecording(app); else StartRecording(app);
        resumeControl();
        return;
    }
    if (id==kFullControl) { ToggleFullscreen(app); if (resume) SetFocus(app.videoWindow); return; }
    if (id==kMenuControl) { ShowAppMenu(app, app.controlMenu, POINT{}); return; }
    if (id==kGuideOpenControl) { SetGuideOpen(app, true); return; }
    if (id==kGuideCloseControl) { SetGuideOpen(app, false); return; }
    if (id==kNotifyPanelCloseControl) { SetNotifyPanelOpen(app, false); return; }
    if (id==kNotifyPanelOpenControl) { StartOpenApp(app); return; }
    if (id==kDumpMenuCommand) {
        if (app.selfTestMenu) { SyncMenu(app); LogMenu(app.menu, L""); }
        return;
    }
    if (id==kPersonCommand) {
        // Any program running as this user can post it, so it acts only in a self-test.
        if (app.selfTestMenu) { app.personInputTick = GetTickCount64(); LOGI("[CONTROL] self-test: person input simulated"); }
        return;
    }
    if (id==kExpireCommand) {
        // Acts only on a simulated license: any program running as this user can post it.
        if (!app.licensing.store.SimulateExpiry()) LOGW("[LICENSE] command %u ignored: no simulated license", id);
        return;
    }
    if (id==kConnectedCommand) {
        // Any program running as this user can post it, so it acts only in a self-test.
        if (app.selfTestMenu && SelfTesting(app)) {
            app.connectedLinePending = true;
            app.connectedLineUntil = 0;
            LOGI("[HELP] self-test: first control simulated; the 'Phone connected' link is due");
        }
        return;
    }
    if (id==kNotifySampleCommand) {
        // Any program running as this user can post it, so it acts only in a notification self-test.
        if (app.selfTestNotificationsGiven && app.notifyStore) {
            ++app.notifySamplesPosted;
            app.notifyStore->Publish(notify_wire::ExtraSample(app.notifySamplesPosted), GetTickCount64());
            LOGI("[NOTIFY] self-test: sample notification %u posted", app.notifySamplesPosted);
        } else {
            LOGW("[NOTIFY] command %u ignored: not a notification self-test with notifications on", id);
        }
        return;
    }
    if (id==IDM_SHOW_NOTIFICATIONS || id==IDM_SHARE_NOTIFICATIONS || id==IDM_NOTIFICATION_APPS ||
        (id>=IDM_NOTIFICATION_APP_FIRST && id<IDM_NOTIFICATION_APP_FIRST+IDM_NOTIFICATION_APP_COUNT)) {
        OnNotificationCommand(app, id);
        return;
    }
    if (id==kNetworkControl) { OpenShell(app, L"network settings", network_check::Advise(app.network).settingsUri); return; }
    if (id==kTrialHelpControl) { OpenHelpLink(app, help_link::kTrialEnded); return; }
    if (id==kNetworkHelpControl) { OpenHelpLink(app, help_link::kNetworkPublic); return; }
    if (id >= static_cast<UINT>(kGuideHelpFirst) && id < static_cast<UINT>(kGuideHelpFirst) + static_cast<UINT>(Guide::Help::Count)) {
        // The guide shows the adapter link only when the adapter cannot control a phone.
        OpenHelpLink(app, help_link::GuideStep(static_cast<Guide::Help>(id - kGuideHelpFirst),
                                               app.adapter == bluetooth_check::Adapter::NoPeripheral));
        return;
    }
    if (id==kStatusControl) {
        // A click on the status bar (WM_LBUTTONUP below): a link only while it shows the
        // one-time "Phone connected" line. Opening it ends the line, so it opens once.
        if (StatusLinkUp(app)) {
            app.connectedLineUntil = 1;  // ended; still non-zero, so the line is not due again in this run
            app.statusLinkOpenedTick = GetTickCount64();
            OpenHelpLink(app, help_link::kConnected);
        }
        return;
    }
    Settings& settings = app.settings;
    // These settings take effect on a fresh service, which ends a session in progress.
    const auto restart = [&](bool video, const wchar_t* what = L"The setting was applied") {
        if (app.connections > 0) {
            app.notice = std::wstring(what) + L", which stopped mirroring. Start Screen Mirroring again on your device.";
        }
        RestartService(app, video);
    };
    const auto& qualities = VideoQualities();
    if (id >= IDM_QUALITY_FIRST && id < IDM_QUALITY_FIRST + qualities.size()) {
        settings.videoQuality = qualities[id - IDM_QUALITY_FIRST].name;
        LOGI("[CFG] SetVideoQualityName('%ls')", settings.videoQuality.c_str());
        settings.Save();
        restart(false);
        return;
    }
    if (id >= IDM_AGENT_WAIT_FIRST && id < IDM_AGENT_WAIT_FIRST + std::size(kAgentWaits)) {
        settings.agentWaitSeconds = kAgentWaits[id - IDM_AGENT_WAIT_FIRST].seconds;
        LOGI("[CONTROL] agent wait after the person's input: %d s", settings.agentWaitSeconds);
        settings.Save();
        return;
    }
    switch (id) {
    case IDM_RENAME: {
        std::wstring name = settings.serverName;
        if (DialogBoxParamW(app.instance, MAKEINTRESOURCEW(IDD_RENAME), app.window, RenameDialogProc,
                            reinterpret_cast<LPARAM>(&name)) == IDOK && name != settings.serverName) {
            settings.serverName = name;
            LOGI("[CFG] SetAirPlayServerName('%s')", WideToUtf8(name).c_str());
            settings.Save();
            restart(false, L"The receiver was renamed");
        }
        break;
    }
    case IDM_RESTART:
        restart(false, L"The AirPlay service was restarted");
        break;
    case IDM_OPEN_LOG_FOLDER:
        OpenShell(app, L"log folder", AppDataDir());
        break;
    case IDM_OPEN_SCREENSHOTS:
    case IDM_OPEN_RECORDINGS: {
        const std::wstring folder = id == IDM_OPEN_SCREENSHOTS ? capture::PicturesFolder(app.captureDir)
                                                               : capture::VideosFolder(app.captureDir);
        if (folder.empty()) {
            Toast(app, L"That folder could not be created. See the log.");
        } else {
            OpenShell(app, id == IDM_OPEN_SCREENSHOTS ? L"screenshots folder" : L"recordings folder", folder);
        }
        break;
    }
    case IDM_EXIT:
        PostMessageW(app.window, WM_CLOSE, 0, 0);
        break;
    case IDM_FPS_30:
    case IDM_FPS_60:
        settings.maxFps = id == IDM_FPS_60 ? 60 : 30;
        settings.Save();
        restart(false);
        break;
    case IDM_DECODER_AUTO:
    case IDM_DECODER_HARDWARE:
    case IDM_DECODER_SOFTWARE:
        settings.decoderMode = id == IDM_DECODER_AUTO ? DecoderMode::Auto
                               : id == IDM_DECODER_HARDWARE ? DecoderMode::Hardware : DecoderMode::Software;
        settings.Save();
        app.decoderOverride = -1;
        restart(true);
        break;
    case IDM_VSYNC:
        settings.vsync = !settings.vsync;
        settings.Save();
        app.video.SetVSync(settings.vsync);
        break;
    case IDM_ALLOW_H265:
        settings.allowH265 = !settings.allowH265;
        settings.Save();
        restart(false);
        break;
    case IDM_FULLSCREEN:
        ToggleFullscreen(app);
        break;
    case IDM_FIT_WINDOW:
        FitWindowToVideo(app);
        break;
    case IDM_ALWAYS_ON_TOP:
        settings.alwaysOnTop = !settings.alwaysOnTop;
        settings.Save();
        if (!app.fullscreen) {
            SetWindowPos(app.window, settings.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        break;
    case IDM_SHOW_STATUS:
        settings.showStatus = !settings.showStatus;
        settings.Save();
        break;
    case IDM_MUTE_SOUND:
        settings.muteSound = !settings.muteSound;
        settings.Save();
        app.audio.SetMuted(settings.muteSound);
        LOGI("[AUDIO] %s", settings.muteSound ? "muted by the user" : "unmuted by the user");
        break;
    case IDM_SETUP_GUIDE:
        SetGuideOpen(app, !app.guideOpen);
        break;
    case IDM_NOTIFICATIONS_PANEL:
        SetNotifyPanelOpen(app, !NotifyPanelShown(app));
        break;
    case IDM_ABOUT:
        ShowAbout(app);
        break;
    case IDM_SUPPORT:
        OpenHelpLink(app, help_link::kHelpMenu);
        break;
    case kPlansControl:
    case IDM_BUY_APP:
        BuyApp(app);
        break;
    case IDM_MANAGE_MONTHLY:
        if (app.licensing.state.monthly && !SelfTesting(app)) {
            OpenShell(app, L"Microsoft subscriptions", L"https://account.microsoft.com/services");
        }
        break;
    case IDM_RATE_APP:
        RateApp(app);
        break;
    }
}

void UpdateControlUi(App& app) {
    const auto state=app.control.State();
    if(!state.focused)app.wheel.Reset();
    app.video.Frames().SetControlState(state.ready,state.busy,state.focused,state.bound,state.sender);
    if(!state.focused && app.controlDragging){app.controlDragging=false;if(GetCapture()==app.videoWindow)ReleaseCapture();}
    bool saveSettings = false;
    if(state.ready && (state.bound!=app.settings.controlPhone || state.sender!=app.settings.controlSender)){
        app.settings.controlPhone=state.bound;app.settings.controlSender=state.sender;saveSettings=true;
    }
    // Every phone chosen so far, so a mirror from any of them finds its phone again.
    if(state.pairs!=app.settings.controlPairs){app.settings.controlPairs=state.pairs;saveSettings=true;}
    if(state.focused){
        app.lastFocusedTick=GetTickCount64();
        if(!app.settings.setupControlled){
            app.settings.setupControlled=true;saveSettings=true;
            if(!app.settings.connectedLinkShown){
                LOGI("[HELP] the phone was controlled for the first time; the 'Phone connected' link is due");
            }
        }
    }
    // A mirror session in which the phone had the keyboard and mouse counts toward the rating line.
    if(app.rateNudge.Observe(app.mirrorRunning,state.focused)){
        LOGI("[RATING] mirror session %d of %d with Bluetooth control",app.rateNudge.sessions,rating::kSessionsBeforeNudge);
        if (SelfTesting(app)) {
            LOGI("[RATING] self-test: sessions=%d shown=%d not saved", app.rateNudge.sessions, app.rateNudge.shown ? 1 : 0);
        } else {
            app.settings.rateControlSessions = app.rateNudge.sessions;
            app.settings.rateNudgeShown = app.rateNudge.shown;
            saveSettings = true;
        }
    }
    bool peersChanged=state.peers.size()!=app.controlPeers.size();
    if(!peersChanged)for(size_t i=0;i<state.peers.size();++i)if(state.peers[i].token!=app.controlPeers[i].token || state.peers[i].name!=app.controlPeers[i].name ||
        state.peers[i].elsewhere!=app.controlPeers[i].elsewhere)peersChanged=true;
    if(peersChanged)app.controlPeers=state.peers;
    app.controlState=state;

    // Status bar: a confirmation for a few seconds, otherwise what Bluetooth control is doing.
    // News from Bluetooth is newer than the confirmation, so it takes the line back at once.
    if(state.message!=app.lastControlMessage){
        app.lastControlMessage=state.message;
        app.toastUntil=0;
    }
    const bool toast=GetTickCount64()<app.toastUntil;
    // Locked, the Bluetooth sentence would only say "disconnected"; say why instead.
    const std::wstring locked=Locked(app) ? L"Choose a plan to resume mirroring and control." : L"";
    // Until Bluetooth control has done anything, an adapter that cannot control a phone is the news.
    const std::wstring adapter=AdapterNotice(app);
    // The rating line: once ever, for 15 s, only on a status bar with nothing more important on it,
    // and only while the person is looking at PhonePort: with another window in front, the line
    // would be spent unseen.
    const ULONGLONG now=GetTickCount64();
    const bool front=GetForegroundWindow()==app.window;
    const bool connectedUp=now<app.connectedLineUntil;
    const bool quiet=!toast && locked.empty() && !state.focused && adapter.empty() && !app.fullscreen && !connectedUp;
    if(app.rateNudgeUntil==0 && !front && !app.rateWaitLogged && app.rateNudge.Due(RateOffered(app),app.licensing.state,quiet)){
        app.rateWaitLogged=true;
        LOGI("[RATING] the one-time line is due; it waits until the PhonePort window is in front");
    }
    // The "Phone connected" link: once ever, at the first quiet moment with PhonePort in front
    // after the phone has been controlled (in this run or an earlier one).
    const bool connectedDue=app.connectedLineUntil==0 &&
        ((app.settings.setupControlled && !app.settings.connectedLinkShown) || app.connectedLinePending);
    if(connectedDue && quiet && front && now>=app.rateNudgeUntil){
        app.connectedLinePending=false;app.connectedLineUntil=now+kConnectedLineMs;
        LOGI("[HELP] showing the one-time 'Phone connected' link in the status bar for %lu s",kConnectedLineMs/1000);
        if (SelfTesting(app)) {
            LOGI("[HELP] self-test: ConnectedLinkShown not saved");
        } else {
            app.settings.connectedLinkShown = true;
            saveSettings = true;
        }
    }
    if(app.rateNudgeUntil==0 && app.rateNudge.Due(RateOffered(app),app.licensing.state,quiet && front && now>=app.connectedLineUntil)){
        app.rateNudge.shown=true;app.rateNudgeUntil=now+kRateNudgeMs;
        LOGI("[RATING] showing the one-time line pointing to Help > Rate PhonePort");
        if (SelfTesting(app)) {
            LOGI("[RATING] self-test: sessions=%d shown=%d not saved", app.rateNudge.sessions, app.rateNudge.shown ? 1 : 0);
        } else {
            app.settings.rateControlSessions = app.rateNudge.sessions;
            app.settings.rateNudgeShown = app.rateNudge.shown;
            saveSettings = true;
        }
    }
    if (saveSettings) {
        app.settings.Save();
    }
    const bool nudge=now<app.rateNudgeUntil;
    const bool connected=now<app.connectedLineUntil;
    const std::wstring text=toast ? app.toast : !locked.empty() ? locked : state.focused ? L"Controlling iPhone - click elsewhere to return"
        : connected ? std::wstring(kConnectedText) : nudge ? std::wstring(kRateNudgeText) : !adapter.empty() ? adapter
        : app.guideOpen && state.message == "Bluetooth control disconnected" ? L"Bluetooth is optional for screen mirroring."
        : Utf8ToWide(state.message);
    const std::wstring detail=StatusDetail(app);
    const std::wstring clock=RecordClock(app);
    const std::wstring trial=TrialLabel(app);
    const std::wstring mute=app.settings.muteSound ? L"PC sound muted" : L"";
    bool notifyWarn=false;
    const std::wstring notify=NotifyStatus(app,notifyWarn);
    const bool usable=state.ready && app.hasPicture;  // decides the dot's colour, so a change repaints
    if(text!=app.lastControlStatus || detail!=app.statusDetail || clock!=app.statusClock || trial!=app.statusLicense || mute!=app.statusMute || notify!=app.statusNotify || usable!=app.statusReady || state.focused!=app.statusFocused){
        app.lastControlStatus=text;app.statusDetail=detail;app.statusClock=clock;app.statusLicense=trial;app.statusMute=mute;app.statusReady=usable;app.statusFocused=state.focused;
        app.statusNotify=notify;app.statusNotifyWarn=notifyWarn;
        SetWindowTextW(app.controlStatus,text.c_str());
        InvalidateRect(app.controlStatus,nullptr,FALSE);
    }

    // Phone button: one control for "pair", "which phone" and "is it connected".
    std::wstring label;
    COLORREF dot=CLR_INVALID;
    const auto boundPeer=std::find_if(app.controlPeers.begin(),app.controlPeers.end(),[&](const ControlPeer& peer){return peer.token==state.bound;});
    if(state.ready || !state.bound.empty()){
        label=boundPeer!=app.controlPeers.end() ? PhoneName(app,*boundPeer) : L"iPhone";
        // Green means usable now: connected, and that phone is the one on screen.
        dot=state.ready && app.hasPicture ? ui::kGood : ui::kWarn;
    }else if(state.waiting){
        // The phone for this mirror is known; the phones listed meanwhile are other phones.
        label=L"Waiting for iPhone…";dot=ui::kAccent;
    }else if(!app.controlPeers.empty()){
        // Every listed phone belongs to another mirror: the one on screen still has to pair.
        const bool candidate=std::any_of(app.controlPeers.begin(),app.controlPeers.end(),[](const ControlPeer& peer){return !peer.elsewhere;});
        label=candidate ? L"Choose phone" : L"Pair this iPhone";dot=ui::kWarn;
    }else if(state.published){
        label=L"Waiting for iPhone…";dot=ui::kAccent;
    }else{
        label=L"Pair Bluetooth";
    }
    if(label!=app.phoneLabel || dot!=app.phoneDot){
        app.phoneLabel=label;app.phoneDot=dot;
        SetWindowTextW(app.controlPeer,label.c_str());
        RelayoutWindow(app);
        InvalidateRect(app.controlPeer,nullptr,FALSE);  // the dot can change while the name stays the same
    }

    const bool wasRecordLabel=app.recordLabelStop;
    app.recordLabelStop=app.recording;
    if(wasRecordLabel!=app.recordLabelStop){
        SetWindowTextW(app.controlRecord,app.recording ? L"Stop" : L"Record");
        InvalidateRect(app.controlRecord,nullptr,FALSE);
    }
    if(app.licensing.asked){
        // Bluetooth waits for the Store's answer and stays off while the license is not active.
        const bool phoneButton=app.serviceStarted;
        if((IsWindowEnabled(app.controlPeer)!=FALSE)!=phoneButton)EnableWindow(app.controlPeer,phoneButton);
    }
    EnableWindow(app.controlHome,state.ready && app.hasPicture && app.mirrorRunning);
    EnableWindow(app.controlShot,app.hasPicture);
    EnableWindow(app.controlRecord,app.hasPicture || app.recording);
    if(app.guideOpen)app.guide.Update(MakeGuideState(app));
}

std::wstring NormalizeNfc(const std::wstring& input) {
    if (input.empty()) {
        return input;
    }
    int needed = NormalizeString(NormalizationC, input.c_str(), static_cast<int>(input.size()), nullptr, 0);
    if (needed <= 0) {
        return input;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const int written = NormalizeString(NormalizationC, input.c_str(), static_cast<int>(input.size()), out.data(), needed);
    if (written <= 0) {
        return input;
    }
    out.resize(static_cast<size_t>(written));
    return out;
}

void PasteToPhone(HWND window,App& app){
    if(GetFocus()!=window || !app.control.State().focused){
        app.control.NoteIgnored(ControlKind::Text);
        return;
    }
    if(!OpenClipboard(window)){app.control.NotifyInputError("Paste unavailable: clipboard is busy.");return;}
    std::wstring text;
    bool valid=false;
    if(IsClipboardFormatAvailable(CF_UNICODETEXT)){
        const auto data=GetClipboardData(CF_UNICODETEXT);
        const auto bytes=data?GlobalSize(data):0;
        const auto chars=static_cast<const wchar_t*>(data?GlobalLock(data):nullptr);
        if(chars){
            // Room for a CRLF after every character of a full paste, plus the terminator.
            const size_t limit=std::min<size_t>(bytes/sizeof(wchar_t),2*kTextLimit+1);
            size_t length=0;while(length<limit && chars[length])++length;
            if(length<limit){text.assign(chars,length);valid=true;}
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    if(!valid){app.control.NotifyInputError("Paste not sent: the clipboard holds no text, or too much of it.");return;}
    const auto typed=TypableText(NormalizeNfc(text));
    if(typed.tooLong){app.control.NotifyInputError("Paste not sent: it has more than 4,096 characters.");return;}
    if(!typed.Ok()){app.control.NotifyInputError(keys::RefusalMessage(typed.refused));return;}
    app.control.SubmitText(typed.text);
}

// Whether a message from the queue is the person's own mouse or keyboard input, for the agent
// wait (Receiver > Agent wait after my input). iosctl's background input is posted to the window,
// and a posted message has no input source. A device has one, and so does input another program
// injects with SendInput, which counts as the person's (remote desktop, a pen tool, iosctl
// --foreground). A press or key always counts. A pointer that only moves counts while PhonePort
// is the front window: crossing the window on the way elsewhere is not using the phone. Windows
// also sends a move when a window changes under a resting pointer; the position tells them apart.
bool IsPersonInput(const MSG& message, HWND mainWindow, POINT& lastMove) {
    const UINT m = message.message;
    const bool press = m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN || m == WM_XBUTTONDOWN ||
                       m == WM_NCLBUTTONDOWN || m == WM_NCRBUTTONDOWN || m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL ||
                       m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
    if (!press) {
        if (m != WM_MOUSEMOVE || GetForegroundWindow() != mainWindow) {
            return false;
        }
        const bool moved = message.pt.x != lastMove.x || message.pt.y != lastMove.y;
        lastMove = message.pt;
        if (!moved) {
            return false;
        }
    }
    INPUT_MESSAGE_SOURCE source{};
    if (!GetCurrentInputMessageSource(&source)) {
        return false;
    }
    return source.originId == IMO_HARDWARE || source.originId == IMO_INJECTED;
}

LRESULT CALLBACK VideoWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if(g_app){
        if(message==WM_SETFOCUS)g_app->control.Focus(true);
        if(message==WM_KILLFOCUS || message==WM_CANCELMODE || (message==WM_CAPTURECHANGED && g_app->controlDragging)){
            g_app->wheel.Reset();
            if(message!=WM_CAPTURECHANGED)g_app->pendingSurrogate=0;
            g_app->controlDragging=false;if(GetCapture()==window)ReleaseCapture();g_app->control.Focus(false);
        }
        if(message==WM_RBUTTONDOWN || message==WM_RBUTTONDBLCLK || message==WM_RBUTTONUP){
            RECT bounds{};GetClientRect(window,&bounds);
            const auto point=MirrorPoint(GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam),bounds.right,bounds.bottom,g_app->pictureWidth,g_app->pictureHeight);
            if(point){
                if(message==WM_RBUTTONUP){
                    g_app->wheel.Reset();
                    g_app->controlDragging=false;if(GetCapture()==window)ReleaseCapture();
                    g_app->control.Invalidate(); // secondary/Home replaces earlier pending input
                    SetFocus(window);g_app->control.Focus(true);
                    g_app->control.Submit(ControlKind::Secondary,point->first,point->second);
                }
                return 0; // one pulse on release; never invoke the PC context menu here
            }
            if(message==WM_RBUTTONUP){
                SetFocus(GetParent(window));g_app->control.Focus(false);
                POINT screen{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};ClientToScreen(window,&screen);
                return SendMessageW(GetParent(window),WM_CONTEXTMENU,reinterpret_cast<WPARAM>(window),MAKELPARAM(screen.x,screen.y));
            }
            return 0;
        }
        if(message==WM_CONTEXTMENU){
            POINT point{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
            if(point.x!=-1 || point.y!=-1){
                ScreenToClient(window,&point);RECT bounds{};GetClientRect(window,&bounds);
                if(MirrorPoint(point.x,point.y,bounds.right,bounds.bottom,g_app->pictureWidth,g_app->pictureHeight))return 0;
            }
            return SendMessageW(GetParent(window),message,wParam,lParam);
        }
        if(message==WM_LBUTTONDOWN || message==WM_LBUTTONDBLCLK || message==WM_MOUSEMOVE || message==WM_LBUTTONUP){
            const bool down=message==WM_LBUTTONDOWN || message==WM_LBUTTONDBLCLK;
            if(GetFocus()==window || down){
                RECT bounds{};GetClientRect(window,&bounds);
                // The bars next to the picture act as the phone's bezel: a press there snaps to
                // the edge, and a drag stays pinned to the edge however far it goes.
                const int bezel=g_app->controlDragging?bounds.right+bounds.bottom:Scale(window,16);
                const auto point=MirrorPoint(GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam),bounds.right,bounds.bottom,g_app->pictureWidth,g_app->pictureHeight,bezel);
                if(down){
                    g_app->wheel.Reset();
                    if(point){SetFocus(window);g_app->control.Focus(true);
                        if(g_app->control.State().focused){g_app->controlDragging=true;SetCapture(window);g_app->control.Submit(ControlKind::Down,point->first,point->second);}
                        else g_app->control.NoteIgnored(ControlKind::Down);}
                    else if(message==WM_LBUTTONDBLCLK){ToggleFullscreen(*g_app);return 0;}
                    // Far out in a bar: not a target. Control stays on; clicking another app returns to Windows.
                } else if(message==WM_LBUTTONUP){
                    if(g_app->controlDragging)g_app->control.Submit(ControlKind::Up,point?point->first:-1,point?point->second:-1);
                    g_app->controlDragging=false;if(GetCapture()==window)ReleaseCapture();
                } else if(point)g_app->control.Submit(ControlKind::Point,point->first,point->second);
            }
            if(message!=WM_MOUSEMOVE)return 0;
        }
        // Each notch goes to the phone as wheel ticks (vertical) or AC pan ticks (horizontal) at the
        // pointer (control_queue.h TicksFor). WM_MOUSEHWHEEL's positive delta scrolls right.
        if((message==WM_MOUSEWHEEL || message==WM_MOUSEHWHEEL) && GetFocus()==window){
            const bool vertical=message==WM_MOUSEWHEEL;
            POINT mouse{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};ScreenToClient(window,&mouse);
            RECT bounds{};GetClientRect(window,&bounds);
            auto point=MirrorPoint(mouse.x,mouse.y,bounds.right,bounds.bottom,g_app->pictureWidth,g_app->pictureHeight);
            if(point && g_app->control.State().focused){
                auto& steps=vertical?g_app->wheel.vertical:g_app->wheel.horizontal;
                const int notches=steps.Add(GET_WHEEL_DELTA_WPARAM(wParam),g_app->video.Frames().Stamp().generation,GetTickCount64());
                const ControlKind kind=WheelKind(vertical,notches);
                for(int i=0;i<std::abs(notches);++i)g_app->control.Submit(kind,point->first,point->second);
            }else{
                g_app->wheel.Reset();
                // On the picture but control is off: say why in the log (rate-limited), as a press does.
                if(point)g_app->control.NoteIgnored(WheelKind(vertical,GET_WHEEL_DELTA_WPARAM(wParam)));
            }
            return 0;
        }
        if(message==WM_CHAR){
            g_app->wheel.Reset();
            // A character typed with Ctrl but not AltGr (Ctrl+Space) belongs to the shortcut sent at
            // key down. AltGr is Ctrl+Alt: its characters are text.
            if((GetKeyState(VK_CONTROL)&0x8000) && !(GetKeyState(VK_MENU)&0x8000))return 0;
            const auto unit=static_cast<wchar_t>(wParam);
            if(unit>=0xD800 && unit<0xDC00){g_app->pendingSurrogate=unit;return 0;}
            std::wstring typedChar;
            if(unit>=0xDC00 && unit<0xE000 && g_app->pendingSurrogate)typedChar={g_app->pendingSurrogate,unit};
            else typedChar.assign(1,unit);
            g_app->pendingSurrogate=0;
            // Enter, Tab, Backspace and Escape went at key down; their characters are not text.
            if(unit<32 || unit==127)return 0;
            if(!g_app->control.State().focused){g_app->control.NoteIgnored(ControlKind::Text);return 0;}
            const auto typed=TypableText(typedChar,1);
            if(typed.Ok())g_app->control.SubmitText(typed.text);
            else g_app->control.NotifyInputError(keys::RefusalMessage(typed.refused));
            return 0;
        }
        if(message==WM_APP_IOSCTL_INPUT){
            if(wParam==0)return kIosctlInputReply;
            if(wParam==3 && lParam==0)return kIosctlInputReply;
            if(wParam==4){
                const ULONGLONG idle=g_app->personInputTick
                    ?std::min<ULONGLONG>(GetTickCount64()-g_app->personInputTick,kIosctlNoPersonInput-1):kIosctlNoPersonInput;
                return static_cast<LRESULT>(kIosctlPersonReply|(static_cast<ULONGLONG>(g_app->settings.agentWaitSeconds)<<32)|idle);
            }
            // A question only: no input, no focus, and not the agent's input for the agent wait.
            if(wParam==5 && lParam==0){
                const ULONGLONG reply=LicenseReply(*g_app);
                if(reply!=g_app->lastLicenseReply){
                    g_app->lastLicenseReply=reply;
                    LOGI("[LICENSE] iosctl asked for the license: kind %llu, days %llu (reply 0x%016llX)",
                         (reply>>8)&0xFF,reply&0xFF,reply);
                }
                return static_cast<LRESULT>(reply);
            }
            if(wParam==6 && lParam==0)return kIosctlWheelReply;
            // iosctl gives this window the focus first, which turns phone control on.
            if(GetFocus()!=window)return 0;
            g_app->wheel.Reset();
            if(wParam==1){
                g_app->controlDragging=false;if(GetCapture()==window)ReleaseCapture();
                g_app->control.Invalidate(); // Home replaces earlier pending input, as the toolbar's does
                if(g_app->control.State().focused)g_app->control.Submit(ControlKind::Home);
                else g_app->control.RejectInput("Home is available while the selected iPhone is visibly mirroring.");
            } else if(wParam==2){
                g_app->control.Submit(ControlKind::Key,0,0,static_cast<unsigned char>(lParam&0xFF),
                                      static_cast<unsigned char>((lParam>>8)&keys::kModifierMask));
            } else if(wParam==3){
                const char32_t cp = static_cast<char32_t>(lParam);
                if(cp==0 || cp>0x10FFFF || (cp>=0xD800 && cp<=0xDFFF))return 0;
                std::wstring text;
                if(cp<=0xFFFF)text.push_back(static_cast<wchar_t>(cp));
                else{const char32_t v=cp-0x10000;text.push_back(static_cast<wchar_t>(0xD800+(v>>10)));text.push_back(static_cast<wchar_t>(0xDC00+(v&0x3FF)));}
                if(!g_app->control.State().focused){g_app->control.NoteIgnored(ControlKind::Text);return 1;}
                const auto typed=TypableText(text,1);
                if(typed.Ok())g_app->control.SubmitText(typed.text);
                else g_app->control.NotifyInputError(keys::RefusalMessage(typed.refused));
                return 1;
            }
            return 0;
        }
        if(message==WM_PASTE){PasteToPhone(window,*g_app);return 0;}
        if(message==WM_KEYDOWN){
            if(wParam==VK_F11 || (wParam==VK_ESCAPE && g_app->fullscreen))return SendMessageW(GetParent(window),message,wParam,lParam);
            // Ctrl acts as Command, and the editing keys do what they do in Windows (pc_keys.h).
            const auto key=pc_keys::Translate(static_cast<unsigned>(wParam),(GetKeyState(VK_CONTROL)&0x8000)!=0,
                                              (GetKeyState(VK_SHIFT)&0x8000)!=0,(GetKeyState(VK_MENU)&0x8000)!=0);
            if(key.route==pc_keys::Route::Paste){
                if(!(lParam&(1LL<<30)))PasteToPhone(window,*g_app);
                return 0;
            }
            if(key.route==pc_keys::Route::Stroke){
                // Auto-repeat outruns BLE (~30 keys/s vs ~10/s) and would expire the queue;
                // skip repeats while earlier input is still being sent.
                if(!((lParam&(1LL<<30)) && g_app->control.State().busy))
                    g_app->control.Submit(ControlKind::Key,0,0,key.stroke.usage,key.stroke.modifiers);
                return 0;
            }
        }
        if(message==WM_SYSKEYDOWN && wParam==VK_RETURN)return SendMessageW(GetParent(window),message,wParam,lParam);
    }
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        ValidateRect(window, nullptr);
        if (g_app) {
            g_app->video.RequestRedraw();
        }
        return 0;
    // Keep parent cursor visibility bookkeeping while the child handles phone input.
    case WM_MOUSEMOVE:
        return SendMessageW(GetParent(window), message, wParam, lParam);
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

LRESULT CALLBACK MainWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    App* app = g_app;
    if (!app) {
        return DefWindowProcW(window, message, wParam, lParam);
    }
    if (message == SecondLaunchMessage()) {
        // PhonePort was started again. This receiver stays the only one; the new
        // process has already brought this window forward and exited.
        const bool wantsFrames = (wParam & 1) != 0;
        LOGI("second launch%s handed over to this receiver", wantsFrames ? " (with --frames)" : "");
        if (wantsFrames && !app->exportFrames) {
            // Started without the launcher, then started again with it: give desktop
            // agents the frame access the launcher asks for instead of a dead end.
            app->exportFrames = app->video.Frames().Start(false);
            if (app->exportFrames) {
                // Start() marks a new interface idle; restore the running mirror's state.
                app->video.Frames().SetActive(app->mirrorRunning);
            } else {
                LOGE("[FRAMES] could not start local frame interface");
            }
        }
        return 0;
    }
    switch (message) {
    case WM_SIZE:
        app->controlDragging=false;if(GetCapture()==app->videoWindow)ReleaseCapture();
        app->control.Invalidate();
        if (app->videoWindow && wParam != SIZE_MINIMIZED) {
            LayoutControls(*app,LOWORD(lParam),HIWORD(lParam));
            InvalidateRect(window, nullptr, FALSE);
            if (app->notifyPanelDue) {
                RefreshNotifyPanel(*app);  // store changes that came while minimized
            }
        }
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        // Room for the button row, plus the setup guide while it is open.
        info->ptMinTrackSize.x = Scale(window, kMinClientWidth + 16) + GuideWidth(*app);
        info->ptMinTrackSize.y = Scale(window, 380);
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if(GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&monitor)){
            info->ptMinTrackSize.x=std::min(info->ptMinTrackSize.x,monitor.rcWork.right-monitor.rcWork.left);
            info->ptMinTrackSize.y=std::min(info->ptMinTrackSize.y,monitor.rcWork.bottom-monitor.rcWork.top);
        }
        return 0;
    }
    case WM_DPICHANGED: {
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        // Fonts are sized for one DPI; rebuild them and lay everything out again.
        RebuildFonts(*app);
        if (app->controlHelp) {
            SendMessageW(app->controlHelp, TTM_SETMAXTIPWIDTH, 0, Scale(window, 380));
        }
        RelayoutWindow(*app);
        return 0;
    }
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item.hwndItem == app->controlStatus) {
            DrawStatus(*app, item);
        } else if (item.hwndItem == app->controlBuy) {
            ui::DrawButton(item, LookFor(*app, item.hwndItem), app->uiBold, app->iconFont);
        } else {
            ui::DrawButton(item, LookFor(*app, item.hwndItem), app->uiFont, app->iconFont);
        }
        return TRUE;
    }
    case WM_SYSCOMMAND:
        // Alt or F10 on its own: there is no menu bar to activate, so open the menu.
        if ((wParam & 0xFFF0) == SC_KEYMENU && lParam == 0 && !app->fullscreen) {
            ShowAppMenu(*app, app->controlMenu, POINT{});
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_ACTIVATEAPP:
        if(!wParam){app->pendingSurrogate=0;app->controlDragging=false;if(GetCapture()==app->videoWindow)ReleaseCapture();app->control.Focus(false);}
        return 0;
    case WM_ENTERMENULOOP:
        app->controlDragging=false;if(GetCapture()==app->videoWindow)ReleaseCapture();
        app->control.Focus(false);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);
        PaintIdle(*app, dc, client);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_INITMENUPOPUP:
        SyncMenu(*app);
        return 0;
    case WM_COMMAND:
        OnCommand(*app, LOWORD(wParam));
        return 0;
    case WM_CONTEXTMENU: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (point.x == -1 && point.y == -1) {
            GetCursorPos(&point);
        }
        ShowAppMenu(*app, nullptr, point);
        return 0;
    }
    case WM_LBUTTONDOWN:
        // The status bar's link opens on a release only when the press began on it.
        app->statusLinkPressed = OnStatusLink(*app, POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        break;
    case WM_LBUTTONDBLCLK: {
        app->statusLinkPressed = false;
        // The first click of a double click on the status bar's link opened it and ended the
        // line. The second click neither opens it again (no press on a link) nor goes full screen.
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const bool justOpened = app->statusLinkOpenedTick &&
                                GetTickCount64() - app->statusLinkOpenedTick <= GetDoubleClickTime() &&
                                OnStatusBar(*app, point);
        if (!justOpened && !OnStatusLink(*app, point)) {
            ToggleFullscreen(*app);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool pressed = app->statusLinkPressed;
        app->statusLinkPressed = false;
        if (pressed && OnStatusLink(*app, POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)})) {
            OnCommand(*app, kStatusControl);
            return 0;
        }
        break;
    }
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(wParam) == window && LOWORD(lParam) == HTCLIENT) {
            POINT point{};
            GetCursorPos(&point);
            ScreenToClient(window, &point);
            if (OnStatusLink(*app, point)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_MOUSEMOVE:
        app->lastMouseMove = GetTickCount();
        SetCursorHidden(*app, false);
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_F11 || (wParam == VK_ESCAPE && app->fullscreen)) {
            ToggleFullscreen(*app);
            return 0;
        }
        break;
    case WM_SYSKEYDOWN:
        if (wParam == VK_RETURN) {  // Alt+Enter
            ToggleFullscreen(*app);
            return 0;
        }
        break;
    case WM_TIMER:
        if(wParam==kControlTimer){UpdateControlUi(*app);return 0;}
        if (wParam == kTickTimer) {
            if (app->server.WatchdogTick() && !app->server.RestartListener()) {
                RestartService(*app, false);
            }
            if (app->videoRecoverAt && GetTickCount64() >= app->videoRecoverAt) {
                RecoverVideo(*app, false);
            }
            // Discovery follows network changes by itself; keep the idle screen and the log in step.
            std::wstring addresses = NetworkSummary();
            if (addresses != app->addresses) {
                LOGI("[NET] local addresses now: %ls", addresses.empty() ? L"none" : addresses.c_str());
                app->addresses = std::move(addresses);
                InvalidateRect(window, nullptr, FALSE);
                RefreshNetwork(*app, true);  // a new network brings its own type and firewall answer
            } else if (GetTickCount64() - app->networkReadAt >= kNetworkPollMs) {
                RefreshNetwork(*app, false);
            }
            if (app->fullscreen && app->hasPicture && GetTickCount() - app->lastMouseMove > kCursorHideMs) {
                SetCursorHidden(*app, true);
            }
            // Records leave the store after an hour, but only when it is read: read it once a minute
            // so they go even when no agent and no panel asks.
            if (app->notifyStore && GetTickCount64() - app->notifyExpiredAt >= 60000) {
                app->notifyExpiredAt = GetTickCount64();
                NotificationQuery query;
                query.limit = 1;
                NotificationPage page = app->notifyStore->Read(query, app->notifyExpiredAt);
                for (auto& record : page.records) {
                    notify::WipeRecordText(record);
                }
            }
        } else if (wParam == kNotifyPanelTimer) {
            KillTimer(window, kNotifyPanelTimer);
            if (app->notifyPanelDue && !IsIconic(window)) {
                RefreshNotifyPanel(*app);
            }
        } else if (wParam == kExitTimer) {
            PostMessageW(window, WM_CLOSE, 0, 0);
        } else if (wParam == kLicenseWaitTimer) {
            OnLicenseWaitEnded(*app);
        } else if (wParam == kLicenseTickTimer) {
            OnLicenseTick(*app);
        } else if (wParam == kAdapterTimer) {
            CheckAdapter(*app);
        } else if (wParam == kOpenAppTimer) {
            OnOpenAppTimer(*app);
        // The two self-test timers act only when their option was given: a timer
        // message can be posted by any program running as this user.
        } else if (wParam == kDeviceLossTimer && app->selfTestDeviceLossSeconds > 0) {
            KillTimer(window, kDeviceLossTimer);
            LOGI("[SELFTEST] simulating a lost graphics device");
            app->video.SimulateDeviceLoss();
        } else if (wParam == kCrashTimer && !app->selfTestCrash.empty()) {
            KillTimer(window, kCrashTimer);
            if (app->selfTestCrash == L"terminate") {
                crash::TestTerminate();
            }
            crash::TestAccessViolation();
        } else if (wParam == kSelfTestCaptureTimer && app->selfTestCaptureArmed) {
            // First firing: capture. Second firing: stop the recording it started.
            KillTimer(window, kSelfTestCaptureTimer);
            if (app->recording) {
                app->selfTestCaptureArmed = false;
                LOGI("[SELFTEST] stopping the recording");
                StopRecording(*app);
            } else {
                if (app->selfTestScreenshot) {
                    LOGI("[SELFTEST] taking a screenshot");
                    TakeScreenshot(*app);
                }
                if (app->selfTestRecordSeconds > 0) {
                    LOGI("[SELFTEST] recording for %d seconds", app->selfTestRecordSeconds);
                    StartRecording(*app);
                    SetTimer(window, kSelfTestCaptureTimer, static_cast<UINT>(app->selfTestRecordSeconds) * 1000, nullptr);
                } else {
                    app->selfTestCaptureArmed = false;
                }
            }
        }
        return 0;

    case WM_APP_CLIENT_REQUEST: {
        const auto requests = app->server.TakeClientRequests();
        if (!requests.empty()) {
            app->client = requests.back();
            app->notice.clear();
            UpdateTitle(*app);
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case WM_APP_CONNECTIONS:
        app->connections = static_cast<int>(wParam);
        if (app->connections == 0) {
            app->control.Mirror(false);
            app->client = ClientInfo{};
            app->mirrorRunning = false;
            SetThreadExecutionState(ES_CONTINUOUS);
        }
        UpdateTitle(*app);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_APP_SERVER_RESET:
        if (!app->server.RestartListener()) {
            RestartService(*app, false);
        }
        return 0;
    case WM_APP_MIRROR_RUNNING:
        app->mirrorRunning = wParam != 0;
        // Keep the display awake while a device is mirroring.
        SetThreadExecutionState(app->mirrorRunning ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
                                                   : ES_CONTINUOUS);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_APP_CONTROL_FRAME:
        if(static_cast<uint64_t>(wParam)==app->video.Frames().Stamp().generation){
            app->pictureWidth=LOWORD(lParam);app->pictureHeight=HIWORD(lParam);
            app->control.Picture(true,app->pictureWidth,app->pictureHeight,static_cast<uint64_t>(wParam));
        }
        return 0;
    case WM_APP_VIDEO_PICTURE:
        app->hasPicture = wParam != 0;
        app->pictureWidth = LOWORD(lParam);
        app->pictureHeight = HIWORD(lParam);
        if (!app->hasPicture) {
            app->controlDragging = false;
            if (GetCapture() == app->videoWindow) {
                ReleaseCapture();
            }
            app->wheel.Reset();
            app->control.Picture(false, 0, 0);
        }
        ShowWindow(app->videoWindow, app->hasPicture ? SW_SHOWNA : SW_HIDE);
        if (app->hasPicture) {
            app->video.RequestRedraw();
            if ((app->selfTestScreenshot || app->selfTestRecordSeconds > 0) && !app->selfTestCaptureUsed) {
                app->selfTestCaptureUsed = true;
                app->selfTestCaptureArmed = true;
                SetTimer(window, kSelfTestCaptureTimer, 700, nullptr);
            }
        } else {
            SetCursorHidden(*app, false);
            // The picture is gone, so there is nothing more to record; keep what was captured.
            StopRecording(*app);
        }
        // The idle screen's guide button comes and goes with the picture.
        RelayoutWindow(*app);
        UpdateTitle(*app);
        return 0;

    case WM_APP_RECORDER: {
        std::vector<RecorderNotice> pending;
        {
            std::lock_guard<std::mutex> lock(app->recorderNotices->mutex);
            pending.swap(app->recorderNotices->items);
        }
        for (const RecorderNotice& notice : pending) {
            OnRecorderNotice(*app, notice);
        }
        return 0;
    }

    case WM_APP_LICENSE:
        // The events wait in the license layer, not in the message: a message in this
        // range can be posted by any program, and must not carry a pointer.
        OnLicenseEvents(*app);
        return 0;

    case WM_APP_ADAPTER:
        OnAdapterChecked(*app, wParam);
        return 0;

    case WM_APP_NETWORK:
        if (auto result = app->networkMonitor.Take()) {
            ApplyNetworkResult(*app, std::move(*result));
        }
        return 0;

    case WM_APP_NOTIFICATIONS:
        // The notification store changed. The status bar shows its state at once; the panel reads
        // the records again (an empty list after a store reset), at most every 250 ms.
        if (app->notifyStore) {
            UpdateControlUi(*app);
            NotifyPanelChanged(*app);
        }
        return 0;

    case WM_APP_VIDEO_DEVICE_LOST:
        RecoverVideo(*app, true);
        return 0;

    case WM_CLOSE:
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        KillTimer(window, kTickTimer);
        KillTimer(window,kControlTimer);
        if (!SelfTesting(*app)) {
            SavePlacement(*app);
        }
        RemovePropW(window, kPrimaryProperty);
        StopOpenApp(*app);  // zeroes an app name still waiting to be typed
        // Stop everything while the windows still exist; the swap chain needs its window.
        Shutdown(*app);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

std::vector<std::string> ParseCommandLine(App& app) {
    std::vector<std::string> warnings;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return warnings;
    }
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--debug") {
            app.debugLog = true;
        } else if (arg == L"--frames") {
            app.exportFrames = true;
        } else if (arg == L"--control-phone" && i + 1 < argc) {
            const auto token=WideToUtf8(argv[++i]);
            if(token.size()==16 && token.find_first_not_of("0123456789abcdef")==std::string::npos)app.controlPhoneOverride=token;
            else warnings.push_back("[CONTROL] --control-phone requires 16 lowercase hexadecimal characters");
        } else if (arg == L"--selftest-audio") {
            app.selfTestAudio = true;
        } else if (arg == L"--selftest-tone") {
            app.selfTestTone = true;
        } else if (arg == L"--selftest-audio-switch") {
            // Silent: behave as if the default playback device changed and watch the stream reopen.
            app.selfTestAudioSwitch = true;
        } else if (arg == L"--selftest-video" && i + 1 < argc) {
            app.selfTestVideo = argv[++i];
        } else if (arg == L"--selftest-device-loss" && i + 1 < argc) {
            // With --selftest-video: report the graphics device lost after this many seconds.
            app.selfTestDeviceLossSeconds = _wtoi(argv[++i]);
        } else if (arg == L"--selftest-crash" && i + 1 < argc) {
            // Fail on purpose to exercise the crash report: "access" or "terminate".
            app.selfTestCrash = argv[++i];
        } else if (arg == L"--selftest-menu") {
            // Lets a test ask for the menu's current labels, check marks and grey-outs in the log.
            app.selfTestMenu = true;
        } else if (arg == L"--selftest-screenshot") {
            // With --selftest-video: save one screenshot once the picture is up.
            app.selfTestScreenshot = true;
        } else if (arg == L"--selftest-record" && i + 1 < argc) {
            // With --selftest-video: record this many seconds once the picture is up.
            app.selfTestRecordSeconds = _wtoi(argv[++i]);
        } else if (arg == L"--capture-dir" && i + 1 < argc) {
            // Screenshots and recordings go here instead of Pictures and Videos.
            app.captureDir = argv[++i];
        } else if (arg == L"--exit-after" && i + 1 < argc) {
            app.exitAfterSeconds = _wtoi(argv[++i]);
        } else if (arg == L"--decoder" && i + 1 < argc) {
            // One-run override for testing; not saved.
            const std::wstring mode = argv[++i];
            app.decoderOverride = mode == L"software" ? 2 : mode == L"hardware" ? 1 : 0;
        } else if (arg == L"--selftest-license") {
            // Simulates the Store's license answer for this run only: no Store call, nothing
            // saved. Counts as a self-test even without a valid value, so it never advertises.
            app.selfTestLicenseGiven = true;
            if (i + 1 < argc) {
                app.selfTestLicense = argv[++i];
            }
        } else if (arg == L"--selftest-rating") {
            // The saved state of the rating line for this run only: 0 to 3 sessions, or shown.
            // Nothing saved, and Help > Rate PhonePort… opens nothing. A self-test even without a value.
            app.selfTestRatingGiven = true;
            if (i + 1 < argc) {
                app.selfTestRating = argv[++i];
            }
        } else if (arg == L"--selftest-bluetooth") {
            // Simulates the launch check of the Bluetooth adapter. A self-test even without a value.
            app.selfTestBluetoothGiven = true;
            if (i + 1 < argc) {
                app.selfTestBluetooth = argv[++i];
            }
            if (app.selfTestBluetooth != L"probe" && !bluetooth_check::ParseSelfTest(app.selfTestBluetooth)) {
                warnings.push_back("[SELFTEST] --selftest-bluetooth needs none, no-peripheral, ready or probe; nothing is simulated");
            }
        } else if (arg == L"--selftest-network") {
            // Gives every connected network this Windows network type. A self-test even without a value.
            app.selfTestNetworkGiven = true;
            if (i + 1 < argc) {
                app.selfTestNetwork = argv[++i];
            }
            if (!network_check::ValidSelfTest(app.selfTestNetwork)) {
                warnings.push_back("[SELFTEST] --selftest-network needs public, private, mixed, public-allowed or unknown; the real network types are shown");
            }
        } else if (arg == L"--selftest-notifications") {
            // Both notification switches on, sample notifications instead of the Bluetooth reader,
            // and the local pipe. A self-test even without a value; nothing is saved.
            app.selfTestNotificationsGiven = true;
            if (i + 1 < argc) {
                app.selfTestNotifications = argv[++i];
            }
            if (app.selfTestNotifications != L"sample" && app.selfTestNotifications != L"empty" &&
                app.selfTestNotifications != L"consent") {
                warnings.push_back("[SELFTEST] --selftest-notifications needs sample, empty or consent; using empty");
                app.selfTestNotifications = L"empty";
            }
        }
    }
    LocalFree(argv);
    return warnings;
}

BOOL CALLBACK FindPrimaryWindow(HWND window, LPARAM result) {
    wchar_t name[64];
    if (GetClassNameW(window, name, ARRAYSIZE(name)) && wcscmp(name, kMainClass) == 0 &&
        GetPropW(window, kPrimaryProperty)) {
        *reinterpret_cast<HWND*>(result) = window;
        return FALSE;
    }
    return TRUE;
}

// A receiver is already running: bring its window forward instead of starting a
// second one beside it.
void HandOverToRunningReceiver(bool wantsFrames) {
    HWND primary = nullptr;
    // The first receiver may still be creating its window.
    for (int attempt = 0; attempt < 50 && !primary; ++attempt) {
        EnumWindows(FindPrimaryWindow, reinterpret_cast<LPARAM>(&primary));
        if (!primary) {
            Sleep(100);
        }
    }
    if (!primary) {
        LOGW("another receiver holds the single-instance slot but its window was not found");
        return;
    }
    if (IsIconic(primary)) {
        ShowWindowAsync(primary, SW_RESTORE);
    }
    SetForegroundWindow(primary);
    PostMessageW(primary, SecondLaunchMessage(), wantsFrames ? 1 : 0, 0);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    App app;
    g_app = &app;
    app.instance = instance;

    HANDLE instanceMutex = nullptr;
    bool logReady = false;
    bool comReady = false;
    bool wsaReady = false;
    bool uiReady = false;
    struct MainCleanup {
        App& app;
        HANDLE& instanceMutex;
        bool& logReady;
        bool& comReady;
        bool& wsaReady;
        bool& uiReady;
        ~MainCleanup() {
            Shutdown(app);
            for (HFONT font : {app.uiFont, app.uiBold, app.uiTitle, app.iconFont}) {
                if (font) {
                    DeleteObject(font);
                }
            }
            if (app.idleIcon) {
                DestroyIcon(app.idleIcon);
            }
            if (app.accelerators) {
                DestroyAcceleratorTable(app.accelerators);
            }
            if (app.menu) {
                DestroyMenu(app.menu);  // never attached to the window, so it is not destroyed with it
            }
            if (uiReady) {
                ui::Shutdown();
            }
            if (instanceMutex) {
                CloseHandle(instanceMutex);
            }
            if (wsaReady) {
                WSACleanup();
            }
            if (comReady) {
                CoUninitialize();
            }
            if (logReady) {
                LOGI("--- PhonePort exiting ---");
                applog::Shutdown();
            }
            g_app = nullptr;
        }
    } cleanup{app, instanceMutex, logReady, comReady, wsaReady, uiReady};

    // Parse CLI before AppDataDir() so self-tests mark settings read-only before any
    // packaged first-run settings carry-over can run.
    const auto cliWarnings = ParseCommandLine(app);
    SetSettingsReadOnly(SelfTesting(app));

    applog::Init(AppDataDir() + L"\\debug.txt");
    logReady = true;
    LOGI("--- PhonePort " APP_VERSION_STRING " starting ---");
    app.packaged = package_info::HasIdentity();
    if (app.packaged) {
        LOGI("[PACKAGE] package identity: %ls", package_info::FamilyName().c_str());
    } else {
        LOGI("[PACKAGE] no package identity (not installed from an MSIX package)");
    }
    LogDataFolder();
    for (const std::string& warning : cliWarnings) {
        LOGW("%s", warning.c_str());
    }
    // A run with --exit-after is unattended and must end on its own, so it saves
    // the report without showing the dialog.
    crash::Install(app.exitAfterSeconds == 0);

    if (!SelfTesting(app)) {
        instanceMutex = CreateMutexW(nullptr, FALSE, kInstanceMutex);
        const DWORD mutexError = GetLastError();
        if ((instanceMutex && mutexError == ERROR_ALREADY_EXISTS) || (!instanceMutex && mutexError == ERROR_ACCESS_DENIED)) {
            LOGI("PhonePort is already running; bringing that receiver forward and exiting");
            HandOverToRunningReceiver(app.exportFrames);
            return 0;
        }
        if (!instanceMutex) {
            LOGW("could not create the single-instance mutex (error %lu)", mutexError);
        }
    }

    // Use OpenSSL's built-in defaults: a system-wide openssl.cnf on the user's
    // PC must not change how pairing and decryption behave here.
    OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) {
        comReady = true;
    } else {
        LOGE("CoInitializeEx failed hr=0x%08lX", hr);
    }
    WSADATA wsa{};
    const int wsaResult = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaResult != 0) {
        LOGE("WSAStartup failed (%d)", wsaResult);
        MessageBoxW(nullptr, L"Windows Sockets could not be initialized.", kAppTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    wsaReady = true;

    app.settings.Load();
    if (app.selfTestNotificationsGiven) {
        // Both switches on and every app, whatever settings.ini says; a self-test saves nothing.
        app.settings.showNotifications = true;
        app.settings.shareNotifications = true;
        app.settings.notificationsExplained = true;
        app.settings.notificationApps.clear();
    }
    if(!app.controlPhoneOverride.empty()){app.settings.controlPhone=app.controlPhoneOverride;app.settings.controlSender.clear();app.settings.Save();}
    if (app.settings.macAddress.empty()) {
        // The device id must stay stable between runs, so it is stored once chosen.
        app.settings.macAddress = AirPlayServer::FindMacAddress();
        if (app.settings.macAddress.empty()) {
            app.settings.macAddress = AirPlayServer::RandomMacAddress();
        }
        app.settings.Save();
    }
    LOGI("[CFG] identity: serverName='%s' deviceId=%s", WideToUtf8(app.settings.serverName).c_str(),
         app.settings.macAddress.c_str());
    InitLicensing(app);
    app.rateNudge.sessions = std::min(app.settings.rateControlSessions, rating::kSessionsBeforeNudge);
    app.rateNudge.shown = app.settings.rateNudgeShown;
    if (app.selfTestRatingGiven) {
        const std::optional<rating::Nudge> simulated = rating::ParseSelfTest(app.selfTestRating);
        if (simulated) {
            app.rateNudge = *simulated;
            LOGI("[RATING] self-test: starting from sessions=%d shown=%d; nothing is saved", app.rateNudge.sessions,
                 app.rateNudge.shown ? 1 : 0);
        } else {
            LOGW("[RATING] --selftest-rating needs 0 to %d or shown; using the saved state, not saving it",
                 rating::kSessionsBeforeNudge);
        }
        if (!app.licensing.asked) {
            LOGW("[RATING] --selftest-rating shows the menu item and the line only with --selftest-license trial:<N> or licensed");
        }
    }

    ui::Startup();
    uiReady = true;

    WNDCLASSEXW mainClass{sizeof(WNDCLASSEXW)};
    mainClass.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    mainClass.lpfnWndProc = MainWindowProc;
    mainClass.hInstance = instance;
    mainClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    mainClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP));
    mainClass.lpszClassName = kMainClass;
    RegisterClassExW(&mainClass);

    WNDCLASSEXW videoClass{sizeof(WNDCLASSEXW)};
    videoClass.style = CS_DBLCLKS;
    videoClass.lpfnWndProc = VideoWindowProc;
    videoClass.hInstance = instance;
    videoClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    videoClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    videoClass.lpszClassName = kVideoClass;
    RegisterClassExW(&videoClass);

    // The menu is shown as a popup (Menu button, right-click, Alt), not as a bar.
    app.menu = BuildMenu(app.notificationAppsMenu);
    app.window = CreateWindowExW(0, kMainClass, kAppTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                                 CW_USEDEFAULT, 1120, 760, nullptr, nullptr, instance, nullptr);
    if (!app.window) {
        LOGE("CreateWindowEx failed (error %lu)", GetLastError());
        return 1;
    }
    ui::StyleWindow(app.window);
    if (instanceMutex) {
        SetPropW(app.window, kPrimaryProperty, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(1)));
    }
    const bool openMaximized = RestorePlacement(app);
    RECT client{};
    GetClientRect(app.window, &client);
    app.videoWindow = CreateWindowExW(0, kVideoClass, L"", WS_CHILD, 0, 0, client.right, client.bottom, app.window,
                                      nullptr, instance, nullptr);
    // Real button windows, drawn by ui::DrawButton: their text names them for
    // screen readers and automation even where only an icon is shown.
    const auto makeButton=[&](const wchar_t* text,int id){
        HWND handle=CreateWindowExW(0,L"BUTTON",text,WS_CHILD|WS_VISIBLE|BS_OWNERDRAW,0,0,1,1,app.window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance,nullptr);
        ui::TrackHover(handle,ui::kChrome);
        return handle;
    };
    app.controlPeer=makeButton(L"Pair Bluetooth",kPeerControl);
    app.controlHome=makeButton(L"Home",kHomeControl);
    app.controlShot=makeButton(L"Screenshot",kShotControl);
    app.controlRecord=makeButton(L"Record",kRecordControl);
    app.controlFull=makeButton(L"Full screen",kFullControl);
    app.controlMenu=makeButton(L"Menu",kMenuControl);
    app.controlGuideOpen=CreateWindowExW(0,L"BUTTON",L"Open the setup guide",WS_CHILD|BS_OWNERDRAW,0,0,1,1,app.window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kGuideOpenControl)),instance,nullptr);
    ui::TrackHover(app.controlGuideOpen,ui::kSurface);
    app.controlNetwork=CreateWindowExW(0,L"BUTTON",L"Open network settings",WS_CHILD|BS_OWNERDRAW,0,0,1,1,app.window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNetworkControl)),instance,nullptr);
    ui::TrackHover(app.controlNetwork,ui::kPanel);
    // Help links: each opens the support page only when the person clicks it.
    app.controlNetworkHelp=CreateWindowExW(0,L"BUTTON",L"Get help with this step",WS_CHILD|BS_OWNERDRAW,0,0,1,1,app.window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kNetworkHelpControl)),instance,nullptr);
    ui::TrackHover(app.controlNetworkHelp,ui::kPanel);
    app.controlStatus=CreateWindowExW(0,L"STATIC",L"Bluetooth control disconnected",WS_CHILD|WS_VISIBLE|SS_OWNERDRAW,0,0,1,1,
        app.window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(kStatusControl)),instance,nullptr);
    app.lastControlStatus=L"Bluetooth control disconnected";
    app.phoneLabel=L"Pair Bluetooth";
    if(app.licensing.asked){
        app.controlPlans=CreateWindowExW(0,L"BUTTON",L"View plan",WS_CHILD|WS_TABSTOP|BS_OWNERDRAW,0,0,1,1,app.window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kPlansControl)),instance,nullptr);
        ui::TrackHover(app.controlPlans,ui::kSurface);
        // The unlock panel's button; hidden unless the Store says the license is not active.
        app.controlBuy=CreateWindowExW(0,L"BUTTON",L"See purchase options",WS_CHILD|BS_OWNERDRAW,0,0,1,1,app.window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDM_BUY_APP)),instance,nullptr);
        ui::TrackHover(app.controlBuy,ui::kSurface);
        app.controlTrialHelp=CreateWindowExW(0,L"BUTTON",L"Questions? Open PhonePort support",WS_CHILD|BS_OWNERDRAW,0,0,1,1,
            app.window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTrialHelpControl)),instance,nullptr);
        ui::TrackHover(app.controlTrialHelp,ui::kSurface);
    }
    Guide::Commands guideCommands;
    guideCommands.pair=kPairControl;
    guideCommands.firstPhone=kPeerFirst;
    guideCommands.close=kGuideCloseControl;
    guideCommands.network=kNetworkControl;
    guideCommands.firstHelp=kGuideHelpFirst;
    if(!app.guide.Create(app.window,instance,guideCommands)){
        LOGW("[UI] the setup guide could not be created (error %lu)",GetLastError());
    }
    if(!app.notifyPanel.Create(app.window,instance,kNotifyPanelCloseControl,kNotifyPanelOpenControl)){
        LOGW("[UI] the notification panel could not be created (error %lu)",GetLastError());
    }
    app.controlHelp=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP|TTS_NOPREFIX,
        CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,app.window,nullptr,instance,nullptr);
    if(app.controlHelp){
        const auto tip=[&](HWND control,const wchar_t* text){
            TOOLINFOW info{sizeof(TOOLINFOW)};info.uFlags=TTF_IDISHWND|TTF_SUBCLASS;info.hwnd=app.window;
            info.uId=reinterpret_cast<UINT_PTR>(control);info.lpszText=const_cast<wchar_t*>(text);
            SendMessageW(app.controlHelp,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&info));
        };
        tip(app.controlPeer,L"Bluetooth mouse and keyboard for an iPhone: pair, choose the phone, or disconnect.");
        tip(app.controlHome,L"Home. Sends Command+H, which works as soon as the iPhone is paired. Right-clicking the picture sends Button 2, which goes Home only after you assign it in AssistiveTouch.");
        tip(app.controlShot,L"Screenshot (F8). Saves the phone's picture to Pictures\\PhonePort and copies it.");
        tip(app.controlRecord,L"Record (F9). Saves video and the phone's sound to Videos\\PhonePort. Press again to stop.");
        tip(app.controlFull,L"Full screen (F11). Esc returns.");
        tip(app.controlMenu,L"Menu (Alt). Also opens with a right-click outside the picture.");
        SendMessageW(app.controlHelp,TTM_SETMAXTIPWIDTH,0,Scale(app.window,380));
        SendMessageW(app.controlHelp,TTM_SETDELAYTIME,TTDT_AUTOPOP,15000);
    }
    ACCEL keys[]={{FVIRTKEY,VK_F8,IDM_SCREENSHOT},{FVIRTKEY,VK_F9,IDM_RECORD},{FVIRTKEY,VK_F11,IDM_FULLSCREEN}};
    app.accelerators=CreateAcceleratorTableW(keys,ARRAYSIZE(keys));
    app.video.SetRecorder(&app.recorder);
    app.audio.SetRecorder(&app.recorder);
    app.audio.SetMuted(app.settings.muteSound);
    if (app.settings.muteSound) {
        LOGI("[AUDIO] muted at start: the saved View > Mute iPhone sound setting");
    }
    RebuildFonts(app);
    // A new user sees the guide first. Someone who already paired a phone has done all of this.
    if(!app.settings.setupGuideSeen && app.settings.controlPhone.empty() && !SelfTesting(app)){
        SetGuideOpen(app,true);
    }
    GetClientRect(app.window,&client);
    LayoutControls(app,client.right,client.bottom);
    // A run that asks the Store starts Bluetooth, AirPlay and the self-test clip when
    // the answer arrives (or the wait for it ends), and not while the license is
    // inactive; see ApplyLicense. Every other run starts them here, as always.
    app.serviceStarted=!app.licensing.asked;
    if(app.serviceStarted)StartControl(app);
    ApplyNotifications(app);  // nothing while Show iPhone notifications is off or the licence is not known yet

    if (!StartVideo(app)) {
        MessageBoxW(app.window, L"Direct3D 11 could not be initialized, so video cannot be shown.", kAppTitle,
                    MB_OK | MB_ICONERROR);
    }
    if (!app.audio.Start()) {
        LOGE("audio pipeline failed to start");
    }
    // Known before the menu is first opened, including in a self-test that never starts the service.
    app.hevcHardware = VideoPipeline::HardwareHevcAvailable();
    app.addresses = NetworkSummary();
    LOGI("[NET] local addresses: %ls", app.addresses.empty() ? L"none" : app.addresses.c_str());
    wchar_t executable[MAX_PATH * 2] = L"";
    const DWORD exeLen = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    if (exeLen == 0 || exeLen >= ARRAYSIZE(executable)) {
        LOGW("[NET] could not read this program's path (error %lu); the firewall check cannot match its rules", GetLastError());
        executable[0] = L'\0';
    }
    app.executable = executable;
    app.packageSid = package_info::Sid();
    app.networkMonitor.Start(app.executable, app.packageSid, [window = app.window, alive = app.alive] {
        if (alive->load()) {
            PostMessageW(window, WM_APP_NETWORK, 0, 0);
        }
    });
    RefreshNetwork(app, true);
    if (!SelfTesting(app) && app.serviceStarted) StartServer(app);
    UpdateTitle(app);

    if (app.settings.alwaysOnTop) {
        SetWindowPos(app.window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    // A shortcut set to open minimized or maximized still wins over the saved state.
    const bool defaultShow = showCommand == SW_SHOWNORMAL || showCommand == SW_SHOWDEFAULT;
    ShowWindow(app.window, openMaximized && defaultShow ? SW_SHOWMAXIMIZED : showCommand);
    UpdateWindow(app.window);
    SetTimer(app.window, kTickTimer, 1000, nullptr);
    SetTimer(app.window,kControlTimer,100,nullptr);
    // Shortly after the window is up, so the first paint does not wait for Bluetooth.
    SetTimer(app.window, kAdapterTimer, kAdapterDelayMs, nullptr);
    if (app.exitAfterSeconds > 0) {
        SetTimer(app.window, kExitTimer, static_cast<UINT>(app.exitAfterSeconds) * 1000, nullptr);
    }
    if (app.selfTestDeviceLossSeconds > 0) {
        SetTimer(app.window, kDeviceLossTimer, static_cast<UINT>(app.selfTestDeviceLossSeconds) * 1000, nullptr);
    }
    if (!app.selfTestCrash.empty()) {
        SetTimer(app.window, kCrashTimer, 1000, nullptr);
    }
    if (app.serviceStarted) {
        StartSelfTestFeed(app);
    }
    if (app.licensing.asked) {
        // The Store's dialogs need their owner window, so this waits until it exists.
        app.licensing.store.Start(app.window, WM_APP_LICENSE, app.licensing.simulated);
        if (!app.licensing.simulated) {
            SetTimer(app.window, kLicenseWaitTimer, kLicenseWaitMs, nullptr);
        }
        SetTimer(app.window, kLicenseTickTimer, kLicenseTickMs, nullptr);
    }

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (IsPersonInput(message, app.window, app.personMovePoint)) {
            const ULONGLONG now = GetTickCount64();
            // One line per burst of use, not one per mouse move.
            if (!app.personInputTick || now - app.personInputTick > 5000) {
                LOGI("[CONTROL] the person is using the PhonePort window; agent wait %d s", app.settings.agentWaitSeconds);
            }
            app.personInputTick = now;
            // The person's own click or key takes over: the rest of an "Open app" sequence is dropped.
            if (app.openAppStep != 0 && message.message != WM_MOUSEMOVE) {
                LOGI("[NOTIFY] opening an app stopped at step %d: the person used the PhonePort window", app.openAppStep);
                StopOpenApp(app);
            }
        }
        // F8, F9 and F11 work wherever the keyboard is, including on the phone picture.
        if (app.accelerators && TranslateAcceleratorW(app.window, app.accelerators, &message)) {
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    return static_cast<int>(message.wParam);
}
