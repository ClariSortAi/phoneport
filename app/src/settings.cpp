#include "settings.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>

#include "log.h"
#include "package_info.h"
#include "phone_pairs.h"

namespace {

constexpr wchar_t kSection[] = L"AirWindows";
std::atomic<bool> g_readOnly{false};

std::wstring IniPath() {
    return AppDataDir() + L"\\settings.ini";
}

std::wstring ReadString(const std::wstring& path, const wchar_t* key, const std::wstring& fallback, DWORD capacity = 512) {
    std::vector<wchar_t> buffer(capacity, L'\0');
    GetPrivateProfileStringW(kSection, key, fallback.c_str(), buffer.data(), capacity, path.c_str());
    return buffer.data();
}

int ReadInt(const std::wstring& path, const wchar_t* key, int fallback) {
    return static_cast<int>(GetPrivateProfileIntW(kSection, key, fallback, path.c_str()));
}

bool ValidMacAddress(const std::string& mac) {
    if (mac.size() != 17) return false;
    for (size_t i = 0; i < mac.size(); ++i) {
        const char c = mac[i];
        if (i % 3 == 2) {
            if (c != ':') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

std::wstring SanitizeIniValue(const std::wstring& value) {
    std::wstring clean;
    clean.reserve(value.size());
    for (wchar_t c : value) {
        if (c != L'\r' && c != L'\n' && c != L'\0') clean.push_back(c);
    }
    return clean;
}

std::wstring DefaultServerName() {
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD size = ARRAYSIZE(name);
    if (GetComputerNameW(name, &size) && size > 0) {
        return name;
    }
    return L"PhonePort";
}

}  // namespace

const std::vector<VideoQuality>& VideoQualities() {
    static const std::vector<VideoQuality> qualities = {
        {L"HD", 1280, 720},
        {L"HD+", 1280, 1280},
        {L"FHD", 1920, 1080},
        {L"FHD+", 1920, 1920},
        {L"QHD", 2560, 1440},
        {L"QHD+", 2560, 2560},
        {L"UHD", 3840, 2160},
    };
    return qualities;
}

const VideoQuality& FindVideoQuality(const std::wstring& name) {
    const auto& all = VideoQualities();
    const auto it = std::find_if(all.begin(), all.end(), [&](const VideoQuality& q) { return name == q.name; });
    return it != all.end() ? *it : all[2];  // FHD
}

namespace {

// What AppDataDir decided, written to the log by LogDataFolder once the log is open.
struct DataNote {
    bool warning;
    std::wstring text;
};
std::vector<DataNote> g_dataNotes;

// The first packaged run starts with an empty data folder. A user who ran the ZIP
// before keeps the paired phones and the receiver name: settings.ini is copied, and
// the original is only read. Later packaged runs keep their own copy.
void CarryOverSettings(const std::wstring& from, const std::wstring& to) {
    if (g_readOnly.load()) {
        return;
    }
    const std::wstring target = to + L"\\settings.ini";
    if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return;
    }
    const std::wstring source = from + L"\\settings.ini";
    if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
        g_dataNotes.push_back({false, L"no settings.ini in " + from + L" to carry over; starting with defaults"});
        return;
    }
    if (CopyFileW(source.c_str(), target.c_str(), TRUE)) {
        const DWORD attrs = GetFileAttributesW(target.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(target.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
        }
        g_dataNotes.push_back({false, L"first packaged run: copied settings.ini from " + from});
    } else {
        g_dataNotes.push_back({true, L"could not copy settings.ini from " + from + L" (error " +
                                         std::to_wstring(GetLastError()) + L"); starting with defaults"});
    }
}

}  // namespace

void SetSettingsReadOnly(bool readOnly) {
    g_readOnly.store(readOnly);
}

std::wstring ClassicDataDir() {
    static std::wstring dir;
    if (!dir.empty()) {
        return dir;
    }
    PWSTR base = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &base))) {
        dir = std::wstring(base) + L"\\AirWindows";
        CoTaskMemFree(base);
    } else {
        wchar_t temp[MAX_PATH] = L"";
        const DWORD length = GetTempPathW(ARRAYSIZE(temp), temp);
        if (length > 0 && length < ARRAYSIZE(temp)) {
            dir = std::wstring(temp, length) + L"AirWindows";
        } else {
            dir = L"AirWindows";
        }
    }
    return dir;
}

std::wstring AppDataDir() {
    static std::wstring dir;
    if (!dir.empty()) {
        return dir;
    }
    // Inside a package, a new %LOCALAPPDATA%\AirWindows would be redirected to a private
    // copy that Explorer and unpackaged scripts never see. The package's own data folder
    // is the same real folder for everyone.
    if (package_info::HasIdentity()) {
        std::wstring error;
        const std::wstring packaged = package_info::LocalFolder(error);
        if (!packaged.empty()) {
            dir = packaged;
            g_dataNotes.push_back({false, L"packaged run: data folder is the package's local folder"});
            CreateDirectoryW(dir.c_str(), nullptr);
            CarryOverSettings(ClassicDataDir(), dir);
            return dir;
        }
        g_dataNotes.push_back({true, L"packaged run, but the package's local folder is unavailable: " + error +
                                         L"; using " + ClassicDataDir() + L", which Windows may redirect"});
    }
    dir = ClassicDataDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void LogDataFolder() {
    LOGI("[DATA] data folder: %ls", AppDataDir().c_str());
    for (const DataNote& note : g_dataNotes) {
        if (note.warning) {
            LOGW("[DATA] %ls", note.text.c_str());
        } else {
            LOGI("[DATA] %ls", note.text.c_str());
        }
    }
    g_dataNotes.clear();
}

void Settings::Load() {
    const std::wstring path = IniPath();
    serverName = ReadString(path, L"AirPlayServerName", DefaultServerName());
    if (serverName.empty()) {
        serverName = DefaultServerName();
    }
    videoQuality = FindVideoQuality(ReadString(path, L"AirPlayVideoQuality", L"FHD")).name;
    maxFps = ReadInt(path, L"AirPlay_FPS", 60) >= 60 ? 60 : 30;
    const int mode = ReadInt(path, L"AirPlay_DecoderMode", 0);
    decoderMode = (mode >= 0 && mode <= 2) ? static_cast<DecoderMode>(mode) : DecoderMode::Auto;
    vsync = ReadInt(path, L"AirPlay_VSync", 1) != 0;
    showStatus = ReadInt(path, L"AirPlay_ShowStatus", 0) != 0;
    alwaysOnTop = ReadInt(path, L"AlwaysOnTop", 0) != 0;
    allowH265 = ReadInt(path, L"AllowH265", 1) != 0;
    muteSound = ReadInt(path, L"MuteSound", 0) != 0;
    agentWaitSeconds = std::clamp(ReadInt(path, L"AgentWaitSeconds", 10), 0, 3600);
    macAddress = WideToUtf8(ReadString(path, L"MacAddress", L""));
    if (!ValidMacAddress(macAddress)) {
        macAddress.clear();
    }
    controlPhone = WideToUtf8(ReadString(path, L"NativeControlPhone", L""));
    if(controlPhone.size()!=16 || controlPhone.find_first_not_of("0123456789abcdef")!=std::string::npos)controlPhone.clear();
    controlSender = WideToUtf8(ReadString(path, L"NativeControlSender", L""));
    if(controlSender.size()!=16 || controlSender.find_first_not_of("0123456789abcdef")!=std::string::npos)controlSender.clear();
    controlPairs = PhonePairs::Parse(WideToUtf8(ReadString(path, L"NativeControlPairs", L""))).Serialize();
    windowLeft = ReadInt(path, L"WindowLeft", 0);
    windowTop = ReadInt(path, L"WindowTop", 0);
    windowRight = ReadInt(path, L"WindowRight", 0);
    windowBottom = ReadInt(path, L"WindowBottom", 0);
    windowMaximized = ReadInt(path, L"WindowMaximized", 0) != 0;
    setupGuideSeen = ReadInt(path, L"SetupGuideSeen", 0) != 0;
    setupControlled = ReadInt(path, L"SetupControlled", 0) != 0;
    connectedLinkShown = ReadInt(path, L"ConnectedLinkShown", 0) != 0;
    freeDownload = ReadString(path, L"FreeDownload", L"0") == L"1";
    previewStart = _wtoi64(ReadString(path, L"PreviewStart", L"0").c_str());
    rateControlSessions = std::clamp(ReadInt(path, L"RateControlSessions", 0), 0, 1000);
    rateNudgeShown = ReadInt(path, L"RateNudgeShown", 0) != 0;
    showNotifications = ReadInt(path, L"ShowNotifications", 0) != 0;
    shareNotifications = ReadInt(path, L"ShareNotifications", 0) != 0;
    notificationApps = NotificationAppText(NotificationAppList(WideToUtf8(ReadString(path, L"NotificationApps", L"", 16384))));
    notificationsExplained = ReadInt(path, L"NotificationsExplained", 0) != 0;
    // Sharing is on only after the person accepted the explanation in this receiver; a copied or
    // hand-edited settings.ini with ShareNotifications=1 alone starts with sharing off.
    if (shareNotifications && !notificationsExplained) {
        shareNotifications = false;
    }
}

std::vector<std::string> NotificationAppList(const std::string& saved) {
    std::vector<std::string> apps;
    size_t start = 0;
    while (start <= saved.size() && apps.size() < 64) {
        const size_t end = std::min(saved.find(';', start), saved.size());
        std::string id = saved.substr(start, end - start);
        const size_t first = id.find_first_not_of(" \t");
        const size_t last = id.find_last_not_of(" \t");
        id = first == std::string::npos ? std::string() : id.substr(first, last - first + 1);
        const bool valid = !id.empty() && id.size() <= 128 && std::all_of(id.begin(), id.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        });
        if (valid && std::find(apps.begin(), apps.end(), id) == apps.end()) apps.push_back(id);
        start = end + 1;
    }
    return apps;
}

std::string NotificationAppText(const std::vector<std::string>& apps) {
    std::string text;
    for (const auto& id : apps) {
        if (!text.empty()) text.push_back(';');
        text += id;
    }
    return text;
}

void Settings::Save() const {
    if (g_readOnly.load()) {
        return;
    }
    const std::wstring path = IniPath();
    std::wstring content;
    content.reserve(1024);
    content.push_back(static_cast<wchar_t>(0xFEFF));  // UTF-16LE BOM for GetPrivateProfile* and PowerShell Unicode
    content += L"[";
    content += kSection;
    content += L"]\r\n";
    const auto line = [&](const wchar_t* key, const std::wstring& value) {
        content += key;
        content.push_back(L'=');
        content += SanitizeIniValue(value);
        content += L"\r\n";
    };
    line(L"AirPlayServerName", serverName);
    line(L"AirPlayVideoQuality", videoQuality);
    line(L"AirPlay_FPS", std::to_wstring(maxFps));
    line(L"AirPlay_DecoderMode", std::to_wstring(static_cast<int>(decoderMode)));
    line(L"AirPlay_VSync", vsync ? L"1" : L"0");
    line(L"AirPlay_ShowStatus", showStatus ? L"1" : L"0");
    line(L"AlwaysOnTop", alwaysOnTop ? L"1" : L"0");
    line(L"AllowH265", allowH265 ? L"1" : L"0");
    line(L"MuteSound", muteSound ? L"1" : L"0");
    line(L"AgentWaitSeconds", std::to_wstring(agentWaitSeconds));
    line(L"MacAddress", Utf8ToWide(macAddress));
    line(L"NativeControlPhone", Utf8ToWide(controlPhone));
    line(L"NativeControlSender", Utf8ToWide(controlSender));
    line(L"NativeControlPairs", Utf8ToWide(controlPairs));
    line(L"WindowLeft", std::to_wstring(windowLeft));
    line(L"WindowTop", std::to_wstring(windowTop));
    line(L"WindowRight", std::to_wstring(windowRight));
    line(L"WindowBottom", std::to_wstring(windowBottom));
    line(L"WindowMaximized", windowMaximized ? L"1" : L"0");
    line(L"SetupGuideSeen", setupGuideSeen ? L"1" : L"0");
    line(L"SetupControlled", setupControlled ? L"1" : L"0");
    line(L"ConnectedLinkShown", connectedLinkShown ? L"1" : L"0");
    if (freeDownload) line(L"FreeDownload", L"1");
    if (previewStart > 0) line(L"PreviewStart", std::to_wstring(previewStart));
    line(L"RateControlSessions", std::to_wstring(rateControlSessions));
    line(L"RateNudgeShown", rateNudgeShown ? L"1" : L"0");
    line(L"ShowNotifications", showNotifications ? L"1" : L"0");
    line(L"ShareNotifications", shareNotifications ? L"1" : L"0");
    line(L"NotificationApps", Utf8ToWide(notificationApps));
    line(L"NotificationsExplained", notificationsExplained ? L"1" : L"0");

    const std::wstring tempPath = path + L".tmp";
    HANDLE file = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        LOGW("settings: could not create %ls (error %lu)", tempPath.c_str(), GetLastError());
        return;
    }
    const DWORD bytes = static_cast<DWORD>(content.size() * sizeof(wchar_t));
    DWORD written = 0;
    const BOOL ok = WriteFile(file, content.data(), bytes, &written, nullptr) && written == bytes;
    const DWORD writeError = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(tempPath.c_str());
        LOGW("settings: failed to write %ls (error %lu)", tempPath.c_str(), writeError);
        return;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }
    if (!MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD moveError = GetLastError();
        DeleteFileW(tempPath.c_str());
        LOGW("settings: could not replace %ls (error %lu)", path.c_str(), moveError);
    }
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}
