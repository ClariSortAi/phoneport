// The receiver's answer to iosctl's license query: WM_APP_IOSCTL_INPUT (WM_APP + 40) sent to
// the video window with wParam 5 and lParam 0. Pure: main.cpp passes the license state;
// LicenseCheck tests this file. The query sends no input and takes no focus.
#pragma once

#include <algorithm>
#include <cstdint>

#include "license_state.h"

namespace iosctl_reply {

// High 32 bits of every answer: "PP0L". A receiver without the query answers 0.
constexpr uint64_t kLicenseTag = 0x5050304C00000000ULL;
constexpr uint64_t kUnknownDays = 255;
// Bit 16: this copy cannot offer Buy PhonePort (it runs as administrator, and the Microsoft
// Store does not sell to an elevated app), so Help > Buy PhonePort is not in its menu.
constexpr uint64_t kCannotBuy = 1ULL << 16;

// Bits 8 to 15. Pending: the Store was asked and has not answered in this run, so the state
// the receiver shows is only its guess (before the wait ends NotStore, after it a fail-open Full).
enum class LicenseKind : uint64_t { Pending = 0, NotStore = 1, Full = 2, Trial = 3, Inactive = 4 };

// Bit 16 is kCannotBuy when `canBuy` is false; bits 17 to 31 are zero. Bits 0 to 7: whole trial
// days left, 0 to 254 (more is sent as 254), or 255 when the days are unknown or the license is
// not a running trial.
inline uint64_t License(bool pending, const store_license::State& state, bool canBuy) {
    LicenseKind kind = LicenseKind::Pending;
    if (!pending) {
        switch (state.kind) {
        case store_license::Kind::NotStore: kind = LicenseKind::NotStore; break;
        case store_license::Kind::Full: kind = LicenseKind::Full; break;
        case store_license::Kind::Trial: kind = LicenseKind::Trial; break;
        case store_license::Kind::Inactive: kind = LicenseKind::Inactive; break;
        }
    }
    const uint64_t days = kind == LicenseKind::Trial && state.daysLeft >= 0
                              ? static_cast<uint64_t>(std::min(state.daysLeft, 254))
                              : kUnknownDays;
    return kLicenseTag | (canBuy ? 0 : kCannotBuy) | static_cast<uint64_t>(kind) << 8 | days;
}

}  // namespace iosctl_reply
