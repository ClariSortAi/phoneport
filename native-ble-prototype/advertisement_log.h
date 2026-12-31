#pragma once
#include <cstdint>
#include <string>

// Log text for GattServiceProvider.AdvertisementStatusChanged. When Windows refuses to advertise,
// StartAdvertising returns normally, AdvertisementStatus reads Aborted, and only this event says why.
// Plain numbers in, so the policy checks can run without a Bluetooth adapter.

// Windows.Devices.Bluetooth.GenericAttributeProfile.GattServiceProviderAdvertisementStatus
inline const char* AdvertisementStatusName(int32_t status) {
    switch (status) {
    case 0: return "Created";
    case 1: return "Stopped";
    case 2: return "Started";
    case 3: return "Aborted";
    case 4: return "StartedWithoutAllAdvertisementData";
    default: return "unknown";
    }
}
// Windows.Devices.Bluetooth.BluetoothError
inline const char* BluetoothErrorName(int32_t error) {
    switch (error) {
    case 0: return "Success";
    case 1: return "RadioNotAvailable";
    case 2: return "ResourceInUse";
    case 3: return "DeviceNotConnected";
    case 4: return "OtherError";
    case 5: return "DisabledByPolicy";
    case 6: return "NotSupported";
    case 7: return "DisabledByUser";
    case 8: return "ConsentRequired";
    case 9: return "TransportNotSupported";
    default: return "unknown";
    }
}
inline std::string AdvertisementLogLine(const std::string& service, int32_t status, int32_t error) {
    return service + " advertising: " + AdvertisementStatusName(status) + " (" + std::to_string(status) +
           "), error " + BluetoothErrorName(error) + " (" + std::to_string(error) + ")";
}
