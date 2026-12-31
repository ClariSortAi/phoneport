#pragma once

#include <string>
#include <vector>

struct GuideState {
    std::wstring receiverName;
    std::wstring addresses;
    bool mirroring = false;
    std::wstring mirrorDevice;
    bool pairingOpen = false;
    std::vector<std::wstring> phones;  // same indices as the phone menu
    std::wstring boundPhone;
    bool chosen = false;
    bool ready = false;
    bool waiting = false;              // the remembered phone has not reconnected
    std::wstring bluetoothStatus;
    std::wstring terms;
    std::wstring adapterProblem;
    std::wstring networkNote;
    bool networkBlocking = false;
    bool packaged = false;
    bool firewallReady = false;

    bool operator==(const GuideState& other) const;
};

enum class GuidePage { Network, Wifi, Mirror, Bluetooth, Pair, Touch, Devices, Choose, Test, Finish };

// Only the guide uses these answers. They never change Bluetooth, saved
// pairings, or the permission to send input. An iOS switch cannot be read
// from a Bluetooth subscription, nor can focus prove a click worked.
struct GuideProgress {
    bool wifi = false;
    bool continueToTouch = false;  // also covers a PC visible only under AssistiveTouch
    bool touch = false;
    bool device = false;
    bool click = false;

    GuidePage Current(const GuideState& state) const {
        if (!state.mirroring && (state.networkBlocking || state.addresses.empty())) return GuidePage::Network;
        // Pairing can also start from the toolbar. Show the time-sensitive
        // instructions now, then come back to any unfinished iPhone steps.
        const bool needsLink = !state.ready && !continueToTouch &&
                               (state.waiting || (state.phones.empty() && !state.chosen));
        if (needsLink && state.pairingOpen && !state.waiting) return GuidePage::Pair;
        if (!state.mirroring) return wifi ? GuidePage::Mirror : GuidePage::Wifi;
        if (needsLink) return GuidePage::Bluetooth;
        if (!touch) return GuidePage::Touch;
        // Neither the Bluetooth link nor a remembered phone can tell us
        // whether iOS has added this PC as an AssistiveTouch pointer.
        if (!device) return GuidePage::Devices;
        if (!state.ready) return GuidePage::Choose;
        return click ? GuidePage::Finish : GuidePage::Test;
    }

    void Changed(const GuideState& before, const GuideState& after) {
        if (after.mirroring) wifi = true;
        else if (after.networkBlocking || after.addresses.empty()) wifi = false;
        if (!after.mirroring || before.mirrorDevice != after.mirrorDevice ||
            (before.ready && (!after.ready || before.boundPhone != after.boundPhone))) {
            continueToTouch = touch = device = false;
        }
        if (!device || !after.ready || before.boundPhone != after.boundPhone) click = false;
    }

    void Confirm(GuidePage page) {
        if (page == GuidePage::Wifi) wifi = true;
        if (page == GuidePage::Bluetooth || page == GuidePage::Pair) continueToTouch = true;
        if (page == GuidePage::Touch) touch = true;
        if (page == GuidePage::Devices) device = true;
        if (page == GuidePage::Test) click = true;
    }

    void Review(GuidePage page) {
        if (page == GuidePage::Mirror) wifi = false;
        else if (page == GuidePage::Choose) device = click = false;
        else touch = device = click = false;
    }
};
