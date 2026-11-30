#pragma once
#include <regex>
#include <string>

// The Bluetooth backend's Status() text without the fields that change while nothing else does,
// so a state that has not changed is not written to the log again. A battery read or write by the
// phone raised read_callbacks, write_callbacks and reads_by_characteristic, and each change wrote a
// line of more than a kilobyte. Subscriptions, publication, input state, the phones that are asleep
// (suspended_phones) and the diagnostics list stay: they are real changes and explain a dropped input.
// In one real log of 3,369 backend lines, the counters alone made about 250; suspended_phones and
// candidates made most of the rest.
inline std::string StableBackendStatus(const std::string& status) {
    static const std::regex counters(
        R"re("(discovery_remaining_ms|battery_level|battery_present|read_callbacks|write_callbacks)":[^,]*,)re");
    static const std::regex readsByCharacteristic(R"re(,"reads_by_characteristic":\{[^}]*\})re");
    return std::regex_replace(std::regex_replace(status, counters, ""), readsByCharacteristic, "");
}
