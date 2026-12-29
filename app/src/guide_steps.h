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

enum class GuidePage { Network, Wifi, Mirror, Touch, Bluetooth, Pair, Choose, Test, Finish };

// Only the guide uses these answers. They never change Bluetooth, saved
// pairings, or the permission to send input. An iOS switch cannot be read
// from a Bluetooth subscription, nor can focus prove a click worked.
struct GuideProgress {
    bool wifi = false;
    bool touch = false;
    bool click = false;

    GuidePage Current(const GuideState& state) const {
        if (!state.mirroring && (state.networkBlocking || state.addresses.empty())) return GuidePage::Network;
        // Pairing can also start from the toolbar. Show the time-sensitive
        // instructions now, then come back to any unfinished iPhone steps.
        if (state.pairingOpen && !state.waiting && !state.ready) return GuidePage::Pair;
        if (!state.mirroring) return wifi ? GuidePage::Mirror : GuidePage::Wifi;
        if (!touch) return GuidePage::Touch;
        if (state.ready) return click ? GuidePage::Finish : GuidePage::Test;
        if (state.waiting || (state.phones.empty() && !state.chosen)) return GuidePage::Bluetooth;
        return GuidePage::Choose;
    }

    void Changed(const GuideState& before, const GuideState& after) {
        if (after.mirroring) wifi = true;
        else if (after.networkBlocking || after.addresses.empty()) wifi = false;
        if (!after.mirroring || before.mirrorDevice != after.mirrorDevice) touch = false;
        if (!touch || !after.ready || before.boundPhone != after.boundPhone) click = false;
    }

    void Confirm(GuidePage page) {
        if (page == GuidePage::Wifi) wifi = true;
        if (page == GuidePage::Touch) touch = true;
        if (page == GuidePage::Test) click = true;
    }

    void Review(GuidePage page) {
        if (page == GuidePage::Mirror) wifi = false;
        else touch = click = false;
    }
};
