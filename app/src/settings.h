// User settings, persisted to settings.ini in AppDataDir().
#pragma once

#include <string>
#include <vector>

enum class DecoderMode { Auto = 0, Hardware = 1, Software = 2 };

struct VideoQuality {
    const wchar_t* name;   // stored value, also the menu label
    int width;
    int height;
};

// The resolutions the receiver can advertise to the sender.
const std::vector<VideoQuality>& VideoQualities();
const VideoQuality& FindVideoQuality(const std::wstring& name);

struct Settings {
    std::wstring serverName;                 // AirPlay name shown on the sender
    std::wstring videoQuality = L"FHD";      // key into VideoQualities()
    int maxFps = 60;
    DecoderMode decoderMode = DecoderMode::Auto;
    bool vsync = true;
    bool showStatus = false;
    bool alwaysOnTop = false;
    bool allowH265 = true;
    bool muteSound = false;                  // View > Mute iPhone sound: the PC's speakers only, not recordings
    // Receiver > Agent wait after my input: how long after the person's last mouse or keyboard
    // use of the PhonePort window, with it in front, iosctl's scripted input stands back. 0 is off.
    int agentWaitSeconds = 10;
    std::string macAddress;                 // "aa:bb:cc:dd:ee:ff"; AirPlay device id
    std::string controlPhone;                // BLE peer fingerprint of the phone last controlled
    std::string controlSender;               // matching AirPlay sender fingerprint
    std::string controlPairs;                // every chosen phone: "sender=phone;sender=phone", newest first
    // Window position from the last run; all zero until one has been saved.
    int windowLeft = 0, windowTop = 0, windowRight = 0, windowBottom = 0;
    bool windowMaximized = false;
    // First-run setup guide: closed at least once, and the phone controlled at least once.
    bool setupGuideSeen = false;
    bool setupControlled = false;
    // The one-time "Phone connected. Open the agent quick start." status bar link was on screen.
    bool connectedLinkShown = false;
    // The one-time line pointing to Help > Rate PhonePort… (rating.h): mirror sessions with
    // Bluetooth control used so far, and whether the line has been shown.
    bool freeDownload = false;   // the Store said this copy was a free download, not a purchase
    long long previewStart = 0;  // earliest Store acquisition or install, Unix seconds
    int rateControlSessions = 0;
    bool rateNudgeShown = false;
    // Receiver > Show iPhone notifications: the notification reader and its in-memory store.
    bool showNotifications = false;
    // Receiver > Let agents read notifications…: the local notification pipe. Needs showNotifications.
    bool shareNotifications = false;
    // Receiver > Notification apps: ';'-separated app identifiers; empty means all apps.
    std::string notificationApps;
    // The one-time explanation before sharing was accepted.
    bool notificationsExplained = false;

    void Load();
    void Save() const;
};

// Where settings.ini, debug.txt and crashes\ live, created on demand. Unpackaged:
// %LOCALAPPDATA%\AirWindows. Packaged (MSIX): the package's local data folder
// (ApplicationData.Current.LocalFolder), which unpackaged tools can open too; the
// first packaged run copies settings.ini from %LOCALAPPDATA%\AirWindows if it exists.
std::wstring AppDataDir();
// Marks this run read-only for settings (self-tests): suppresses first-run carry-over
// and turns Settings::Save() into a no-op. Call before the first AppDataDir() call.
void SetSettingsReadOnly(bool readOnly);
// %LOCALAPPDATA%\AirWindows, the folder an unpackaged run uses. Not created here.
std::wstring ClassicDataDir();
// Writes the data folder, and what the first packaged run carried over, to the log.
void LogDataFolder();

// Settings::notificationApps as a list, and back. Only identifiers of letters, digits, '.', '-'
// and '_' (at most 128 characters each, at most 64 of them) are kept.
std::vector<std::string> NotificationAppList(const std::string& saved);
std::string NotificationAppText(const std::vector<std::string>& apps);

std::string WideToUtf8(const std::wstring& text);
std::wstring Utf8ToWide(const std::string& text);
