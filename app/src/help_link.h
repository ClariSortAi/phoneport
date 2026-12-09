// Help links: the support page at the section for one setup step, for a link the person
// clicks. Pure: no UI, no shell, no network. main.cpp passes AIRWINDOWS_SUPPORT_URL and the
// app version; LicenseCheck tests this file. PhonePort never opens one of these by itself.
#pragma once

#include <string>

namespace help_link {

// The step names the support page has a section for. The website gives each one an element
// with that id; keep both lists the same.
constexpr wchar_t kAdapterMissing[] = L"adapter-missing";
constexpr wchar_t kAdapterNoPeripheral[] = L"adapter-no-peripheral";
constexpr wchar_t kNetworkPublic[] = L"network-public";
constexpr wchar_t kMirror[] = L"mirror";
constexpr wchar_t kPair[] = L"pair";
constexpr wchar_t kChoosePhone[] = L"choose-phone";
constexpr wchar_t kTrialEnded[] = L"trial-ended";
constexpr wchar_t kHelpMenu[] = L"help-menu";
constexpr wchar_t kConnected[] = L"connected";  // the success link, once, after the first control

// The setup guide's support links (Guide::Help), in the order of their WM_COMMAND ids: the
// guide sends its first help id plus this number (41016 for Network up to 41020). Append new
// places at the end; LicenseCheck pins these numbers.
enum class GuidePlace { Network = 0, Adapter = 1, Mirror = 2, Pair = 3, ChoosePhone = 4, Count = 5 };

// The step a guide link opens. The adapter link names what the launch check found
// (`noPeripheral`: an adapter without the peripheral role; otherwise no adapter).
inline const wchar_t* GuideStep(GuidePlace place, bool noPeripheral) {
    switch (place) {
    case GuidePlace::Network: return kNetworkPublic;
    case GuidePlace::Adapter: return noPeripheral ? kAdapterNoPeripheral : kAdapterMissing;
    case GuidePlace::Mirror: return kMirror;
    case GuidePlace::Pair: return kPair;
    case GuidePlace::ChoosePhone: return kChoosePhone;
    case GuidePlace::Count: break;
    }
    return kHelpMenu;  // not a place: the support page's top, as Help > PhonePort support
}

// `base`?v=`version`&s=`step`#`step`. The query tells the website which step and version sent
// the visit; the fragment scrolls to the step's section without script. Nothing else is added.
// A base with a query of its own keeps it (joined with '&'); a fragment of its own is dropped,
// since it would hide the query and the step's fragment replaces it.
inline std::wstring Build(const std::wstring& base, const std::wstring& version, const wchar_t* step) {
    const std::wstring page = base.substr(0, base.find(L'#'));
    const wchar_t* join = page.find(L'?') == std::wstring::npos ? L"?" : L"&";
    return page + join + L"v=" + version + L"&s=" + step + L"#" + step;
}

}  // namespace help_link
