#include "native_hid_backend.h"
#include "discovery_window.h"
#include "advertisement_log.h"
#include "battery_level.h"
#include "absolute_buttons.h"
#include "subscriber_selection.h"
#include "peer_state.h"
#include "key_strokes.h"
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iomanip>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;
using Bytes = std::vector<uint8_t>;

namespace {
guid Uuid(uint16_t id) { return {id, 0, 0x1000, {0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb}}; }
template <typename Op>
auto Await(Op const& op, std::chrono::milliseconds timeout, const char* what) {
    if (op.wait_for(timeout) == Windows::Foundation::AsyncStatus::Started) {
        try { op.Cancel(); } catch (...) {}
        throw std::runtime_error(std::string(what) + " timed out");
    }
    return op.GetResults();
}
IBuffer MakeBuffer(const Bytes& bytes) {
    DataWriter writer;
    writer.WriteBytes(bytes);
    return writer.DetachBuffer();
}
const Bytes kReportMap = {
    0x05,0x01,0x09,0x06,0xA1,0x01,0x85,0x01,0x05,0x07,0x19,0xE0,0x29,0xE7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,0x95,0x01,0x75,0x08,0x81,0x01,
    0x05,0x08,0x19,0x01,0x29,0x05,0x95,0x05,0x75,0x01,0x91,0x02,0x95,0x01,0x75,0x03,0x91,0x01,
    0x05,0x07,0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,0x95,0x06,0x75,0x08,0x81,0x00,0xC0,
    0x05,0x01,0x09,0x02,0xA1,0x01,0x85,0x02,0x09,0x01,0xA1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x05,0x15,0x00,0x25,0x01,0x95,0x05,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x03,0x81,0x01,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,
    0x15,0x81,0x25,0x7F,0x75,0x08,0x95,0x03,0x81,0x06,
    0x05,0x0C,0x0A,0x38,0x02,0x95,0x01,0x81,0x06,0xC0,0xC0,
    // Absolute pointer adapted from xhoantran/iphone-use (MIT), report ID changed
    // to3 to preserve our qualified keyboard1 and relative mouse2. See LICENSE-iphone-use.
    0x05,0x01,0x09,0x02,0xA1,0x01,0x85,0x03,0x09,0x01,0xA1,0x00,
    0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,
    0x95,0x03,0x75,0x01,0x81,0x02,0x95,0x01,0x75,0x05,0x81,0x01,
    0x05,0x01,0x09,0x30,0x09,0x31,0x16,0x00,0x00,0x26,0xFF,0x7F,
    0x75,0x10,0x95,0x02,0x81,0x02,0xC0,0xC0
};
std::string Fingerprint(const hstring& id) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : to_string(id)) { hash ^= c; hash *= 1099511628211ull; }
    std::ostringstream out; out << std::hex << std::setfill('0') << std::setw(16) << hash;
    return out.str();
}
// Keys a single press may carry: letters and digits (with a modifier they are shortcuts),
// Enter, Escape, Backspace, Tab, Space, common shortcut punctuation, Page Up, forward Delete,
// Page Down and the arrows.
bool PressableUsage(uint8_t usage) {
    return (usage >= keys::kA && usage <= keys::k0) || (usage >= keys::kEnter && usage <= keys::kSpace) ||
           usage == keys::kMinus || usage == keys::kEqual || usage == keys::kLeftBracket || usage == keys::kRightBracket ||
           usage == keys::kComma || usage == keys::kPeriod ||
           usage == keys::kPageUp || usage == keys::kDelete || usage == keys::kPageDown ||
           (usage >= keys::kRight && usage <= keys::kUp);
}
}

struct NativeHidBackend::Impl : std::enable_shared_from_this<Impl> {
    GattServiceProvider provider{nullptr};
    GattServiceProvider batteryProvider{nullptr};
    bool hidPublicationPending = false, batteryPublicationPending = false;
    std::map<std::string, GattLocalCharacteristic> chars;
    std::map<std::string, Bytes> values{{"keyboard",Bytes(8)}, {"mouse",Bytes(5)}, {"absolute",Bytes(5)}, {"leds",Bytes(1)}, {"protocol",{1}}, {"battery",{0}}};
    std::vector<std::function<void()>> unregister;
    mutable std::mutex stateMutex;
    std::condition_variable cancelCv;
    std::mutex sendMutex;
    std::mutex advertisementMutex;
    hstring bound, lastBound;
    bool enabled = false, closed = false, diagnosticReads = false, stopCallReturned = false;
    PeerHidStates<hstring> peerStates; // suspend and protocol mode, per phone
    DiscoveryWindow discovery;
    uint64_t enableDeadline = 0, actionDeadline = 0;
    uint64_t readCallbacks = 0, writeCallbacks = 0, subscriptionCallbacks = 0, diagnosticCount = 0;
    std::deque<std::pair<std::string, uint32_t>> diagnostics;
    std::map<std::string, std::string> lastRelease{{"keyboard","not_attempted"},{"mouse","not_attempted"}};
    std::map<std::string, uint64_t> readsByCharacteristic;
    std::map<hstring, BluetoothLEDevice> peerDevices;
    bool persistentPublication = false;
    bool haveAbsolutePosition = false;
    bool deadKeyPending = false;
    // iOS glides the AssistiveTouch pointer to each new absolute position instead of
    // jumping. A button change sent before it arrives turns a tap into a drag or cuts a
    // drag short, so Send holds button changes until a recent jump has had time to land.
    static constexpr double kSettleMsPerUnit = 0.03; // ~560 ms for a centre-to-corner jump
    static constexpr uint64_t kSettleCapMs = 800;
    int lastAbsX = -1, lastAbsY = -1, lastAbsButtons = -1;
    uint64_t settleUntil = 0;
    std::function<void(const std::string&)> trace; // guarded by stateMutex; invoked unlocked
    std::function<bool()> inputGuard;
    std::atomic<bool> cancel{true};

    void Trace(const std::string& line) const {
        std::function<void(const std::string&)> cb;
        { std::lock_guard<std::mutex> lock(stateMutex); cb = trace; }
        if (cb) cb(line);
    }

    void Diagnostic(const std::string& stage, uint32_t code) {
        std::lock_guard<std::mutex> lock(stateMutex);
        ++diagnosticCount;
        diagnostics.emplace_back(stage,code);
        if (diagnostics.size() > 8) diagnostics.pop_front();
        if (diagnosticCount <= 8) {
            std::ostringstream line;
            line << "{\"diagnostic\":\"" << stage << "\",\"hresult\":\"0x" << std::hex << std::setw(8)
                 << std::setfill('0') << code << "\",\"error_number\":" << std::dec << diagnosticCount << "}";
            std::cerr << line.str() << std::endl;
        }
    }

    unsigned SubscriptionCount(const char* name) const {
        auto found = chars.find(name);
        return found == chars.end() ? 0 : found->second.SubscribedClients().Size();
    }

    using ClientPair = std::pair<GattSubscribedClient, GattSubscribedClient>;
    std::map<hstring, ClientPair> Clients() const {
        std::map<hstring, GattSubscribedClient> keyboard, mouse;
        auto collect = [&](const char* name, auto& output) {
            auto found = chars.find(name);
            if (found != chars.end()) for (auto client : found->second.SubscribedClients()) {
                if (client.Session().SessionStatus() == GattSessionStatus::Active)
                    output.emplace(client.Session().DeviceId().Id(), client);
            }
        };
        collect("keyboard", keyboard); collect("mouse", mouse);
        std::map<hstring, ClientPair> result;
        for (auto& pair : keyboard) {
            auto other = mouse.find(pair.first);
            if (other != mouse.end()) result.emplace(pair.first, ClientPair{pair.second, other->second});
        }
        return result;
    }

    // Mutex order: sendMutex, then stateMutex. A newly selected phone has an unknown pointer
    // position and no held input, whatever the phone before it was left with.
    void ForgetPointer() { // sendMutex and stateMutex held
        haveAbsolutePosition = false; lastAbsX = lastAbsY = lastAbsButtons = -1; settleUntil = 0;
        values["keyboard"] = Bytes(8); values["mouse"] = Bytes(5); values["absolute"] = Bytes(5);
    }

    void SubscriptionChanged() {
        const auto clients = Clients();
        std::set<hstring> present;
        for (const char* name : {"keyboard","mouse","absolute"}) {
            auto found = chars.find(name);
            if (found != chars.end()) for (auto client : found->second.SubscribedClients()) present.insert(client.Session().DeviceId().Id());
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            ++subscriptionCallbacks; discovery.Extend(GetTickCount64(),30000);
            peerStates.Retain(present);
            // A different phone subscribing must not cancel the selected phone.
            // Loss of that selected keyboard/mouse pair still invalidates input.
            if (bound.empty() || clients.find(bound) == clients.end()) {
                cancel=true;enabled=false;bound=hstring{};
                values["keyboard"] = Bytes(8); values["mouse"] = Bytes(5);
                values["absolute"] = AbsoluteButtons(values["absolute"], haveAbsolutePosition, 0);
            }
        }
        cancelCv.notify_all();
    }

    void Read(const std::string& name, GattReadRequestedEventArgs const& args) {
        auto deferral = args.GetDeferral();
        try {
            { std::lock_guard<std::mutex> lock(stateMutex); ++readCallbacks; ++readsByCharacteristic[name]; discovery.Extend(GetTickCount64(),30000); }
            auto request = Await(args.GetRequestAsync(), std::chrono::milliseconds(3000), "GetRequestAsync(read)");
            if (request) {
                Bytes value;
                bool permitted;
                const auto peer = args.Session().DeviceId().Id();
                {
                    // Every paired phone may finish its HID setup, so a second phone is ready to be
                    // selected while the first is in use. Only the selected phone sees live report values.
                    std::lock_guard<std::mutex> lock(stateMutex);
                    permitted = !closed;
                    const bool selected = !bound.empty() && bound == peer;
                    if (name == "protocol") value = {peerStates.Protocol(peer)};
                    else if (!selected && (name == "keyboard" || name == "mouse" || name == "absolute")) value = Bytes(values.at(name).size());
                    else value = values.at(name);
                }
                bool available = true;
                if (name == "battery") {
                    SYSTEM_POWER_STATUS power{};
                    const bool powerAvailable = GetSystemPowerStatus(&power) != FALSE;
                    const auto level = BatteryLevel(powerAvailable, power.BatteryFlag, power.BatteryLifePercent);
                    available = level.has_value();
                    if (available) value = {*level};
                }
                if (!permitted) request.RespondWithProtocolError(0x08);
                else if (!available) request.RespondWithProtocolError(0x0e); // unknown is not a fabricated level
                else if (request.Offset() > value.size()) request.RespondWithProtocolError(0x07);
                else {
                    const size_t start = request.Offset(), end = std::min(value.size(), start + request.Length());
                    request.RespondWithValue(MakeBuffer(Bytes(value.begin() + start, value.begin() + end)));
                }
            }
        } catch (hresult_error const& error) { cancel = true; cancelCv.notify_all(); Diagnostic("read_"+name,static_cast<uint32_t>(error.code())); }
        catch (...) { cancel = true; cancelCv.notify_all(); Diagnostic("read_"+name,0x80004005); }
        deferral.Complete();
    }

    void Write(const std::string& name, GattWriteRequestedEventArgs const& args) {
        auto deferral = args.GetDeferral();
        try {
            { std::lock_guard<std::mutex> lock(stateMutex); ++writeCallbacks; discovery.Extend(GetTickCount64(),30000); }
            auto request = Await(args.GetRequestAsync(), std::chrono::milliseconds(3000), "GetRequestAsync(write)");
            if (request) {
                const auto reader = DataReader::FromBuffer(request.Value());
                bool valid = request.Offset() == 0 && reader.UnconsumedBufferLength() == 1;
                const uint8_t value = valid ? reader.ReadByte() : 0;
                if (name != "leds") valid = valid && value <= 1;
                const auto peer = args.Session().DeviceId().Id();
                // Logged so a phone's sleep and wake can be read beside the mirror's pause and resume.
                if (valid && name == "control") Trace("phone " + Fingerprint(peer) + (value == 0 ? " suspended" : " resumed"));
                if (valid) {
                    // A phone suspends when it locks. That is its own state: it stops the
                    // input in progress only when it is the selected phone.
                    bool canceled = false;
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        if (name == "leds") values[name] = {value};
                        else if (name == "control" ? peerStates.Suspend(peer, value == 0, bound)
                                                   : peerStates.SetProtocol(peer, value, bound)) {
                            cancel = true; enabled = false; canceled = true;
                            values["keyboard"] = Bytes(8); values["mouse"] = Bytes(5);
                            values["absolute"] = AbsoluteButtons(values["absolute"], haveAbsolutePosition, 0);
                        }
                    }
                    if (canceled) cancelCv.notify_all();
                }
                if (request.Option() == GattWriteOption::WriteWithResponse) {
                    if (valid) request.Respond(); else request.RespondWithProtocolError(0x13);
                }
            }
        } catch (hresult_error const& error) { cancel = true; cancelCv.notify_all(); Diagnostic("write_"+name,static_cast<uint32_t>(error.code())); }
        catch (...) { cancel = true; cancelCv.notify_all(); Diagnostic("write_"+name,0x80004005); }
        deferral.Complete();
    }

    struct PendingHandler {
        std::string name;
        GattLocalCharacteristic characteristic{nullptr};
        GattCharacteristicProperties properties{};
        bool fixed = false;
    };
    std::vector<PendingHandler> pendingHandlers;

    void Characteristic(const std::string& name, uint16_t id, GattCharacteristicProperties properties,
                        const Bytes* fixed = nullptr, Bytes reference = {}) {
        GattLocalCharacteristicParameters parameters;
        parameters.CharacteristicProperties(properties);
        parameters.ReadProtectionLevel(GattProtectionLevel::EncryptionRequired);
        parameters.WriteProtectionLevel(GattProtectionLevel::EncryptionRequired);
        if (fixed && !diagnosticReads) parameters.StaticValue(MakeBuffer(*fixed));
        if (fixed && diagnosticReads) {
            std::lock_guard<std::mutex> lock(stateMutex);
            values[name] = *fixed;
        }
        auto service = name == "battery" ? batteryProvider.Service() : provider.Service();
        auto result = Await(service.CreateCharacteristicAsync(Uuid(id), parameters), std::chrono::milliseconds(4000), "CreateCharacteristicAsync");
        if (result.Error() != BluetoothError::Success) throw std::runtime_error("Characteristic creation failed: " + name);
        auto characteristic = result.Characteristic();
        chars.emplace(name, characteristic);
        pendingHandlers.push_back({name, characteristic, properties, fixed != nullptr});
        if (!reference.empty()) {
            GattLocalDescriptorParameters descriptor;
            descriptor.ReadProtectionLevel(GattProtectionLevel::EncryptionRequired);
            descriptor.StaticValue(MakeBuffer(reference));
            auto descriptorResult = Await(characteristic.CreateDescriptorAsync(Uuid(0x2908), descriptor), std::chrono::milliseconds(4000), "CreateDescriptorAsync");
            if (descriptorResult.Error() != BluetoothError::Success) throw std::runtime_error("Report Reference creation failed");
        }
    }

    // Registers all GATT event callbacks only after `chars` and `values` are completely
    // populated, eliminating concurrent std::map modification from WinRT callback threads.
    void RegisterHandlers() {
        auto self = shared_from_this();
        for (const auto& entry : pendingHandlers) {
            auto characteristic = entry.characteristic;
            const std::string& name = entry.name;
            const auto properties = entry.properties;
            if ((!entry.fixed || diagnosticReads) && (properties & GattCharacteristicProperties::Read) != GattCharacteristicProperties::None) {
                auto token = characteristic.ReadRequested([self,name](auto const&, auto const& args) { self->Read(name,args); });
                unregister.push_back([characteristic,token] { characteristic.ReadRequested(token); });
            }
            if ((properties & (GattCharacteristicProperties::Write | GattCharacteristicProperties::WriteWithoutResponse)) != GattCharacteristicProperties::None) {
                auto token = characteristic.WriteRequested([self,name](auto const&, auto const& args) { self->Write(name,args); });
                unregister.push_back([characteristic,token] { characteristic.WriteRequested(token); });
            }
            if ((properties & GattCharacteristicProperties::Notify) != GattCharacteristicProperties::None) {
                auto token = characteristic.SubscribedClientsChanged([self](auto const&, auto const&) {
                    try { self->SubscriptionChanged(); }
                    catch (hresult_error const& error) { self->cancel = true; self->cancelCv.notify_all(); self->Diagnostic("subscriptions",static_cast<uint32_t>(error.code())); }
                    catch (...) { self->cancel = true; self->cancelCv.notify_all(); self->Diagnostic("subscriptions",0x80004005); }
                });
                unregister.push_back([characteristic,token] { characteristic.SubscribedClientsChanged(token); });
            }
        }
        pendingHandlers.clear();
        RegisterAdvertisementLog("hid",provider);
        RegisterAdvertisementLog("battery",batteryProvider);
    }

    // Log only. StartAdvertising returns normally when Windows refuses; the reason comes only in this event.
    void RegisterAdvertisementLog(const char* service, GattServiceProvider const& item) {
        auto self = shared_from_this();
        auto token = item.AdvertisementStatusChanged([self,service](auto const&, GattServiceProviderAdvertisementStatusChangedEventArgs const& args) {
            try { self->Trace(AdvertisementLogLine(service,static_cast<int32_t>(args.Status()),static_cast<int32_t>(args.Error()))); }
            catch (hresult_error const& error) { self->Diagnostic(std::string("advertising_")+service,static_cast<uint32_t>(error.code())); }
            catch (...) { self->Diagnostic(std::string("advertising_")+service,0x80004005); }
        });
        unregister.push_back([item,token] { item.AdvertisementStatusChanged(token); });
    }

    void CheckSendGuardsLocked() {
        if (cancel || (inputGuard && !inputGuard()))
            throw std::runtime_error("Input was canceled before it was sent. Click the phone picture to try again.");
        if (GetTickCount64() > actionDeadline)
            throw std::runtime_error("Input took too long to send and was dropped. Click the phone picture to try again.");
        if (peerStates.Suspended(bound))
            throw std::runtime_error("The selected iPhone is asleep. Wake it, or choose the phone that is on screen.");
        if (peerStates.Protocol(bound) != 1)
            throw std::runtime_error("The selected iPhone asked for boot-mode input, which is not supported.");
    }

    void Send(const std::string& name, const Bytes& value, bool release = false) {
        std::lock_guard<std::mutex> serialized(sendMutex);
        hstring target;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            // These reach the status line, so each says what stopped the input.
            if (!release) CheckSendGuardsLocked();
            target = release && bound.empty() ? lastBound : bound;
        }
        GattSubscribedClient client{nullptr};
        if (release) {
            if (!target.empty()) for (auto subscriber : chars.at(name).SubscribedClients()) {
                if (subscriber.Session().DeviceId().Id() == target && subscriber.Session().SessionStatus() == GattSessionStatus::Active)
                    client = subscriber;
            }
        } else {
            const auto clients = Clients();
            auto found = clients.find(target);
            if (!target.empty() && found != clients.end()) {
                for (auto subscriber : chars.at(name).SubscribedClients()) {
                    if (subscriber.Session().DeviceId().Id() == target && subscriber.Session().SessionStatus() == GattSessionStatus::Active)
                        client = subscriber;
                }
            }
        }
        if (!client) throw std::runtime_error("Bound client lost report subscriptions; observe and bind again");
        if (value.size() > client.MaxNotificationSize()) throw std::runtime_error("Report exceeds notification size");
        if (name == "absolute" && value.size() == 5) {
            const int x = value[1] | value[2] << 8, y = value[3] | value[4] << 8;
            const auto now = GetTickCount64();
            const bool buttonChange = lastAbsButtons >= 0 && value[0] != lastAbsButtons;
            const uint64_t waited = (!release && buttonChange && now < settleUntil) ? settleUntil - now : 0;
            if (waited) {
                // Interruptible wait so focus loss/cancel/suspend wakes immediately and
                // re-validates every guard before sending a button transition.
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(waited);
                std::unique_lock<std::mutex> lock(stateMutex);
                while (std::chrono::steady_clock::now() < until) {
                    if (cancel || (inputGuard && !inputGuard()) || GetTickCount64() > actionDeadline ||
                        peerStates.Suspended(bound) || peerStates.Protocol(bound) != 1) break;
                    cancelCv.wait_until(lock, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
                }
                CheckSendGuardsLocked();
            }
            if (!release && value[0] == 0 && lastAbsX >= 0) {
                // Only hover jumps need a settle guard before a subsequent press; held drag
                // moves keep continuous motion so swipe inertia is not killed before release.
                const double jump = std::hypot(double(x - lastAbsX), double(y - lastAbsY));
                if (jump > 1000) settleUntil = std::max(settleUntil,
                    GetTickCount64() + std::min<uint64_t>(kSettleCapMs, uint64_t(jump * kSettleMsPerUnit)));
            }
            // Trace presses, drags and releases (not hover) so a gesture can be read from the log.
            if (value[0] || buttonChange) {
                std::ostringstream line;
                line << "abs x=" << x << " y=" << y << " buttons=" << int(value[0]) << " settle_wait_ms=" << waited;
                Trace(line.str());
            }
            lastAbsX = x; lastAbsY = y; lastAbsButtons = value[0];
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            values[name] = value;
            if(name == "absolute") haveAbsolutePosition = true;
        }
        auto operation = chars.at(name).NotifyValueAsync(MakeBuffer(value), client);
        if (operation.wait_for(std::chrono::seconds(1)) != Windows::Foundation::AsyncStatus::Completed) {
            operation.Cancel();
            throw std::runtime_error("Notification timeout; outcome unknown, do not replay");
        }
        if (operation.GetResults().Status() != GattCommunicationStatus::Success)
            throw std::runtime_error("Notification failed; outcome unknown, do not replay");
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }

    // Wait at least minimumMs and until a hover jump's settle time has passed, waking early on a
    // cancel, then check every send guard again. For input that is not an absolute button change.
    void WaitForSettle(uint64_t minimumMs) {
        uint64_t settle;
        { std::lock_guard<std::mutex> serialized(sendMutex); settle = settleUntil; }
        const auto now = GetTickCount64();
        const uint64_t waited = std::max<uint64_t>(minimumMs, now < settle ? settle - now : 0);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(waited);
        std::unique_lock<std::mutex> lock(stateMutex);
        while (std::chrono::steady_clock::now() < until) {
            if (cancel || (inputGuard && !inputGuard()) || GetTickCount64() > actionDeadline ||
                peerStates.Suspended(bound) || peerStates.Protocol(bound) != 1) break;
            cancelCv.wait_until(lock, std::min(until, std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
        }
        CheckSendGuardsLocked();
    }

    void BeginAction(uint64_t durationMs = 2000) {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!enabled || closed || (inputGuard && !inputGuard()) || discovery.Failed(GetTickCount64()) || GetTickCount64() > enableDeadline)
            throw std::runtime_error("Enable one action while watching the bound phone");
        enabled = false; actionDeadline = GetTickCount64() + durationMs; cancel = false;
    }

    void StopAdvertising() {
        std::lock_guard<std::mutex> serialized(advertisementMutex);
        if (!provider) return;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!discovery.active && !discovery.stopping) return;
        }
        { std::lock_guard<std::mutex> lock(stateMutex); discovery.Attempt(GetTickCount64()); }
        auto stopOne = [&](const char* name, GattServiceProvider const& item, bool& pending) {
            { std::lock_guard<std::mutex> lock(stateMutex); if (!pending) return; }
            try {
                item.StopAdvertising();
                // Windows may leave AdvertisementStatus at Started after a
                // successful stop. Track each successful API return exactly once.
                std::lock_guard<std::mutex> lock(stateMutex); pending = false;
            } catch (hresult_error const& error) {
                Diagnostic(std::string("stop_")+name,static_cast<uint32_t>(error.code()));
            } catch (...) { Diagnostic(std::string("stop_")+name,0x80004005); }
        };
        stopOne("hid",provider,hidPublicationPending);
        stopOne("battery",batteryProvider,batteryPublicationPending);
        std::string closedLine;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!hidPublicationPending && !batteryPublicationPending) {
                stopCallReturned = true;
                discovery.ConfirmStopped();
                // The status line leaves these counters out. They tell a phone that never reached
                // the services from one that read them and did not subscribe.
                closedLine = "publication closed; since Bluetooth control started: reads=" + std::to_string(readCallbacks) +
                    " writes=" + std::to_string(writeCallbacks) + " subscription_changes=" + std::to_string(subscriptionCallbacks);
            }
        }
        if (!closedLine.empty()) Trace(closedLine);
    }
};

NativeHidBackend::NativeHidBackend() : impl_(std::make_shared<Impl>()) {}
NativeHidBackend::~NativeHidBackend() { try { Shutdown(); } catch (...) {} }
void NativeHidBackend::Initialize(bool diagnosticReads) {
    auto& s = *impl_;
    s.diagnosticReads = diagnosticReads;
    auto adapter = Await(BluetoothAdapter::GetDefaultAsync(), std::chrono::milliseconds(4000), "Bluetooth adapter lookup");
    // These two reach the user as the status line, so they say what to do next.
    if (!adapter) throw std::runtime_error("No Bluetooth adapter found. Turn Bluetooth on in Windows, then click Pair Bluetooth.");
    if (!adapter.IsLowEnergySupported() || !adapter.IsPeripheralRoleSupported())
        throw std::runtime_error("This PC's Bluetooth adapter cannot act as a keyboard and mouse (no BLE peripheral role). Mirroring still works.");
    auto result = Await(GattServiceProvider::CreateAsync(Uuid(0x1812)), std::chrono::milliseconds(4000), "HID service creation");
    if (result.Error() != BluetoothError::Success) throw std::runtime_error("HID service creation failed");
    s.provider = result.ServiceProvider();
    const auto read = GattCharacteristicProperties::Read, write = GattCharacteristicProperties::WriteWithoutResponse;
    const Bytes info{0x11,0x01,0,2};
    s.Characteristic("info",0x2A4A,read,&info);
    s.Characteristic("map",0x2A4B,read,&kReportMap);
    s.Characteristic("control",0x2A4C,write);
    s.Characteristic("protocol",0x2A4E,read|write);
    s.Characteristic("keyboard",0x2A4D,read|GattCharacteristicProperties::Notify,nullptr,{1,1});
    s.Characteristic("leds",0x2A4D,read|write|GattCharacteristicProperties::Write,nullptr,{1,2});
    s.Characteristic("mouse",0x2A4D,read|GattCharacteristicProperties::Notify,nullptr,{2,1});
    s.Characteristic("absolute",0x2A4D,read|GattCharacteristicProperties::Notify,nullptr,{3,1});
    auto batteryResult = Await(GattServiceProvider::CreateAsync(Uuid(0x180f)), std::chrono::milliseconds(4000), "Battery service creation");
    if (batteryResult.Error() != BluetoothError::Success) throw std::runtime_error("Battery service creation failed");
    s.batteryProvider = batteryResult.ServiceProvider();
    s.Characteristic("battery",0x2A19,read);
    s.RegisterHandlers();
}
void NativeHidBackend::Advertise(unsigned seconds) {
    if (seconds < 1 || seconds > 120) throw std::invalid_argument("Discovery must be 1..120 seconds");
    std::lock_guard<std::mutex> serialized(impl_->advertisementMutex);
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->discovery.active || impl_->discovery.stopping) throw std::runtime_error("Discovery already active");
    }
    GattServiceProviderAdvertisingParameters batteryParameters;
    batteryParameters.IsConnectable(true); batteryParameters.IsDiscoverable(true);
    impl_->batteryProvider.StartAdvertising(batteryParameters);
    try {
        GattServiceProviderAdvertisingParameters parameters;
        parameters.IsConnectable(true); parameters.IsDiscoverable(true);
        impl_->provider.StartAdvertising(parameters);
    } catch (...) {
        try { impl_->batteryProvider.StopAdvertising(); } catch (...) {}
        throw;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->batteryPublicationPending = true;
        impl_->hidPublicationPending = true;
        impl_->discovery.Start(GetTickCount64(), seconds);
        impl_->stopCallReturned = false;
    }
}
void NativeHidBackend::OpenDiscovery(unsigned seconds) {
    if (seconds < 1 || seconds > 120) throw std::invalid_argument("Discovery must be 1..120 seconds");
    {
        std::lock_guard<std::mutex> serialized(impl_->advertisementMutex);
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->discovery.active && !impl_->discovery.stopping) {
            impl_->discovery.Start(GetTickCount64(),seconds); // the service stays published throughout
            return;
        }
    }
    Advertise(seconds);
}
void NativeHidBackend::SetTrace(std::function<void(const std::string&)> trace) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->trace = std::move(trace);
}
void NativeHidBackend::ExtendDiscovery(unsigned seconds) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->discovery.Extend(GetTickCount64(), seconds * 1000ull);
}
void NativeHidBackend::Poll() {
    bool expired;
    // Withdrawing the service destroys subscriptions, so keep it while any phone is
    // subscribed and waiting to be selected; the phone's departure then ends discovery.
    // Once stopping has already started, finish stopping so a mid-stop subscription
    // cannot stall StopAdvertising() until PublicationStopFailed().
    const bool subscribed = impl_->SubscriptionCount("keyboard") + impl_->SubscriptionCount("mouse") +
        impl_->SubscriptionCount("absolute") > 0;
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        const auto now = GetTickCount64();
        expired = impl_->discovery.ShouldAttempt(now) &&
            (impl_->discovery.stopping || (!subscribed && !(impl_->persistentPublication && !impl_->bound.empty())));
        if (impl_->enabled && now > impl_->enableDeadline) impl_->enabled = false;
    }
    if (expired) impl_->StopAdvertising();
}
bool NativeHidBackend::PublicationStopFailed() const {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->discovery.Failed(GetTickCount64());
}
void NativeHidBackend::KeepPublishedWhileBound(bool keep) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->persistentPublication = keep;
}
void NativeHidBackend::SetActionGuard(std::function<bool()> guard) {
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    impl_->inputGuard = std::move(guard);
}
void NativeHidBackend::CancelInput() {
    impl_->cancel = true;
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->enabled = false;
    }
    impl_->cancelCv.notify_all();
}
NativeHidView NativeHidBackend::Inspect() {
    NativeHidView view;
    const auto clients = impl_->Clients();
    for (auto it = impl_->peerDevices.begin(); it != impl_->peerDevices.end(); ) {
        if (clients.find(it->first) == clients.end()) {
            try { it->second.Close(); } catch (...) {}
            it = impl_->peerDevices.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& entry : clients) {
        auto found = impl_->peerDevices.find(entry.first);
        if (found == impl_->peerDevices.end()) {
            auto device = Await(BluetoothLEDevice::FromIdAsync(entry.first), std::chrono::milliseconds(3000), "Bluetooth peer lookup");
            if (!device) continue;
            found = impl_->peerDevices.emplace(entry.first,device).first;
        }
        if (found->second.ConnectionStatus() != BluetoothConnectionStatus::Connected) continue;
        NativeHidPeer peer{Fingerprint(entry.first),to_string(found->second.Name()),false};
        for (auto absolute : impl_->chars.at("absolute").SubscribedClients())
            if (absolute.Session().DeviceId().Id() == entry.first && absolute.Session().SessionStatus() == GattSessionStatus::Active) peer.absolute = true;
        view.peers.push_back(std::move(peer));
    }
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    view.bound = impl_->bound.empty() ? "" : Fingerprint(impl_->bound);
    view.published = impl_->discovery.active;
    view.persistent = impl_->persistentPublication && !impl_->bound.empty();
    return view;
}
NativeHidSelected NativeHidBackend::SelectedPhone() const {
    NativeHidSelected selected;
    hstring bound;
    { std::lock_guard<std::mutex> lock(impl_->stateMutex); bound = impl_->bound; }
    if (bound.empty()) return selected;
    selected.deviceId.assign(bound.c_str(), bound.size());
    selected.fingerprint = Fingerprint(bound);
    try {
        const auto clients = impl_->Clients();
        if (clients.find(bound) == clients.end()) return selected;
        bool absolute = false;
        for (auto client : impl_->chars.at("absolute").SubscribedClients())
            if (client.Session().DeviceId().Id() == bound && client.Session().SessionStatus() == GattSessionStatus::Active) absolute = true;
        // Inspect's cache: the device object it opened while this phone was subscribed.
        auto found = impl_->peerDevices.find(bound);
        selected.connected = absolute && found != impl_->peerDevices.end() &&
            found->second.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    } catch (hresult_error const& error) {
        impl_->Diagnostic("selected_phone", static_cast<uint32_t>(error.code()));
    }
    return selected;
}
std::string NativeHidBackend::Status() const {
    const auto clients = impl_->Clients();
    const auto keyboardCount = impl_->SubscriptionCount("keyboard"), mouseCount = impl_->SubscriptionCount("mouse");
    const auto absoluteCount = impl_->SubscriptionCount("absolute");
    const auto advertisementStatus = impl_->provider ? static_cast<int>(impl_->provider.AdvertisementStatus()) : -1;
    const auto batteryAdvertisementStatus = impl_->batteryProvider ? static_cast<int>(impl_->batteryProvider.AdvertisementStatus()) : -1;
    SYSTEM_POWER_STATUS power{};
    const bool powerAvailable = GetSystemPowerStatus(&power) != FALSE;
    const auto batteryLevel = BatteryLevel(powerAvailable,power.BatteryFlag,power.BatteryLifePercent);
    const auto now = GetTickCount64();
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    std::ostringstream out;
    out << "{\"backend\":\"native_cpp_winrt\",\"characteristics\":" << impl_->chars.size()
        << ",\"advertisement_status\":" << advertisementStatus
        << ",\"battery_advertisement_status\":" << batteryAdvertisementStatus
        << ",\"battery_level\":" << (batteryLevel ? std::to_string(*batteryLevel) : "null")
        << ",\"battery_source\":\"GetSystemPowerStatus\""
        << ",\"battery_present\":" << (!powerAvailable || power.BatteryFlag == 255 ? "null" : (power.BatteryFlag & 128) ? "false" : "true")
        << ",\"hid_publication_pending\":" << (impl_->hidPublicationPending ? "true" : "false")
        << ",\"battery_publication_pending\":" << (impl_->batteryPublicationPending ? "true" : "false")
        << ",\"discovery_active\":" << (impl_->discovery.active ? "true" : "false")
        << ",\"stop_pending\":" << (impl_->discovery.stopping ? "true" : "false")
        << ",\"stop_attempts\":" << impl_->discovery.attempts
        << ",\"stop_call_returned\":" << (impl_->stopCallReturned ? "true" : "false")
        << ",\"discovery_remaining_ms\":" << (impl_->discovery.active && now < impl_->discovery.deadline ? impl_->discovery.deadline-now : 0)
        << ",\"publication_stop_failed\":" << (impl_->discovery.Failed(GetTickCount64()) ? "true" : "false")
        << ",\"keyboard_subscriptions\":" << keyboardCount << ",\"mouse_subscriptions\":" << mouseCount
        << ",\"absolute_subscriptions\":" << absoluteCount
        << ",\"read_callbacks\":" << impl_->readCallbacks << ",\"write_callbacks\":" << impl_->writeCallbacks
        << ",\"subscription_callbacks\":" << impl_->subscriptionCallbacks
        << ",\"input_enabled\":" << (impl_->enabled ? "true" : "false")
        << ",\"suspended\":" << (impl_->peerStates.Suspended(impl_->bound) ? "true" : "false")
        << ",\"suspended_phones\":" << impl_->peerStates.SuspendedCount()
        << ",\"bound\":\"" << (impl_->bound.empty() ? "" : Fingerprint(impl_->bound)) << "\",\"candidates\":[";
    bool first = true;
    for (auto& client : clients) { if (!first) out << ','; first = false; out << '"' << Fingerprint(client.first) << '"'; }
    out << "],\"read_write_encryption_required\":true,\"active_encryption_verified\":false,\"outcome_verified\":false"
        << ",\"last_release\":{\"keyboard\":\"" << impl_->lastRelease.at("keyboard") << "\",\"mouse\":\"" << impl_->lastRelease.at("mouse") << "\"}"
        << ",\"diagnostic_count\":" << impl_->diagnosticCount << ",\"diagnostics\":[";
    first = true;
    for (auto& entry : impl_->diagnostics) {
        if (!first) out << ','; first = false;
        out << "{\"stage\":\"" << entry.first << "\",\"hresult\":\"0x" << std::hex << std::setfill('0') << std::setw(8) << entry.second << "\"}" << std::dec;
    }
    out << "],\"diagnostic_reads\":" << (impl_->diagnosticReads ? "true" : "false") << ",\"reads_by_characteristic\":{";
    first = true;
    for (auto& entry : impl_->readsByCharacteristic) {
        if (!first) out << ','; first = false;
        out << '"' << entry.first << "\":" << entry.second;
    }
    out << "}}";
    return out.str();
}
void NativeHidBackend::Bind(const std::string& fingerprint) {
    const auto clients = impl_->Clients();
    const auto selected = UniqueSubscriber(clients, [&](const auto& peer) { return Fingerprint(peer.first) == fingerprint; });
    if (fingerprint.empty() || selected == clients.end())
        throw std::runtime_error("Select one unambiguous keyboard/mouse subscriber by fingerprint");
    auto device = Await(BluetoothLEDevice::FromIdAsync(selected->first), std::chrono::milliseconds(3000), "Bluetooth peer lookup");
    if (!device) throw std::runtime_error("Cannot inspect subscribed peer");
    const bool paired = device.DeviceInformation().Pairing().IsPaired();
    device.Close();
    if (!paired) throw std::runtime_error("Complete Windows/iPhone pairing first");
    bool leaving;
    { std::lock_guard<std::mutex> lock(impl_->stateMutex); leaving = !impl_->bound.empty() && impl_->bound != selected->first; }
    if (leaving) Stop(); // release the phone being left while it is still the selected one
    {
        std::lock_guard<std::mutex> serialized(impl_->sendMutex);
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->lastBound != selected->first) impl_->ForgetPointer();
        impl_->bound = impl_->lastBound = selected->first; impl_->enabled = false; impl_->cancel = true;
    }
    // StopAdvertising withdraws the GATT service and destroys report subscriptions.
    // Binding only selects the peer; publication remains until the existing deadline.
}
void NativeHidBackend::Unbind() {
    Stop(); // releases go to the phone being left
    std::lock_guard<std::mutex> serialized(impl_->sendMutex);
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    // lastBound goes too: a later Stop must not send releases to a phone nobody selected.
    impl_->bound = impl_->lastBound = hstring{}; impl_->enabled = false; impl_->cancel = true;
    impl_->ForgetPointer();
}
void NativeHidBackend::EnableOneAction() {
    const auto clients = impl_->Clients();
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    if (impl_->closed || impl_->discovery.Failed(GetTickCount64()) || impl_->bound.empty() || clients.find(impl_->bound) == clients.end())
        throw std::runtime_error("Bind the intended phone first");
    impl_->enabled = true; impl_->enableDeadline = GetTickCount64() + 2000;
}
void NativeHidBackend::Move(int dx, int dy) {
    impl_->BeginAction();
    try {
        if (dx < -127 || dx > 127 || dy < -127 || dy > 127) throw std::invalid_argument("Movement is -127..127");
        impl_->Send("mouse",{0,static_cast<uint8_t>(dx),static_cast<uint8_t>(dy),0,0});
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::Click() {
    impl_->BeginAction();
    try {
        impl_->Send("mouse",{1,0,0,0,0});
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::Point(int x, int y) {
    impl_->BeginAction();
    try {
        if (x < 0 || x > 32767 || y < 0 || y > 32767) throw std::invalid_argument("Point coordinates are 0..32767");
        impl_->Send("absolute",{0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)});
    } catch (...) { Stop(); throw; }
    // Releases only keyboard/relative buttons. A zero absolute report would warp the pointer.
    Stop();
}
void NativeHidBackend::Tap(int x, int y) {
    impl_->BeginAction();
    try {
        if (x < 0 || x > 32767 || y < 0 || y > 32767) throw std::invalid_argument("Tap coordinates are 0..32767");
        impl_->Send("absolute",{0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)});
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        impl_->Send("mouse",{1,0,0,0,0});
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        impl_->Send("mouse",{0,0,0,0,0});
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::TapAbsolute(int x, int y) {
    impl_->BeginAction();
    try {
        if (x < 0 || x > 32767 || y < 0 || y > 32767) throw std::invalid_argument("Tap coordinates are 0..32767");
        Bytes position{0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)};
        impl_->Send("absolute",position);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        position[0]=1;impl_->Send("absolute",position);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        position[0]=0;impl_->Send("absolute",position);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::Pointer(int x, int y, bool down, bool transition) {
    impl_->BeginAction();
    try {
        if(x<0 || x>32767 || y<0 || y>32767) throw std::invalid_argument("Pointer coordinates are 0..32767");
        Bytes position{0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)};
        int fromX = -1, fromY = -1;
        if (down && !transition) {
            std::lock_guard<std::mutex> serialized(impl_->sendMutex);
            fromX = impl_->lastAbsX;
            fromY = impl_->lastAbsY;
        }
        if (down && !transition && fromX >= 0) {
            // A held move is a drag. One large jump with the button down is not a reliable
            // drag on iOS (it can land as a tap where the press began), so send the path in
            // steps of about 1,000 units, as a hand moving the mouse would.
            const double dist = std::hypot(double(x - fromX), double(y - fromY));
            const int steps = std::min(12, int(std::ceil(dist / 1000.0)));
            for (int i = 1; i < steps; ++i) {
                const int sx = fromX + (x - fromX) * i / steps, sy = fromY + (y - fromY) * i / steps;
                impl_->Send("absolute",Bytes{1,static_cast<uint8_t>(sx),static_cast<uint8_t>(sx>>8),static_cast<uint8_t>(sy),static_cast<uint8_t>(sy>>8)});
            }
        }
        if(down && transition) {
            impl_->Send("absolute",position);
            // Let iOS hit-test the new position first; a 60 ms dwell missed a small send button.
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        position[0]=down?1:0; impl_->Send("absolute",position);
    } catch (...) { Stop(); throw; }
}
void NativeHidBackend::Wheel(int x, int y, int wheel, int pan, int ticks) {
    impl_->BeginAction(3000);
    try {
        if(x<0 || x>32767 || y<0 || y>32767) throw std::invalid_argument("Wheel coordinates are 0..32767");
        if(wheel<-1 || wheel>1 || pan<-1 || pan>1 || (wheel==0 && pan==0) || ticks<1 || ticks>16)
            throw std::invalid_argument("Wheel ticks are -1..1, 1..16 of them");
        // iOS scrolls what is under the pointer: hover there first and let a long jump settle.
        impl_->Send("absolute",Bytes{0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)});
        impl_->WaitForSettle(60);
        const Bytes tick{0,0,0,static_cast<uint8_t>(static_cast<int8_t>(wheel)),static_cast<uint8_t>(static_cast<int8_t>(pan))};
        for(int i=0;i<ticks;++i) impl_->Send("mouse",tick);
        impl_->Trace("wheel=" + std::to_string(wheel) + " pan=" + std::to_string(pan) + " ticks=" + std::to_string(ticks));
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::HomeButton(int x,int y) {
    impl_->BeginAction();
    try {
        Bytes position;bool known;
        {std::lock_guard<std::mutex> lock(impl_->stateMutex);
          known=impl_->haveAbsolutePosition;position=AbsoluteButtons(impl_->values["absolute"],known,0);}
        if(x!=-1 || y!=-1){
            if(x<0 || x>32767 || y<0 || y>32767)throw std::invalid_argument("Secondary click coordinates are 0..32767");
            position={0,static_cast<uint8_t>(x),static_cast<uint8_t>(x>>8),static_cast<uint8_t>(y),static_cast<uint8_t>(y>>8)};
            known=false; // explicit right-click position must precede the button pulse
        }
        if(!known){
            impl_->Send("absolute",position); // first-use neutral positioning, never a left click
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        impl_->Send("absolute",AbsoluteButtons(position,true,2));
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        impl_->Send("absolute",AbsoluteButtons(position,true,0));
    } catch (...) { Stop(); throw; }
    Stop();
}
void NativeHidBackend::PressKey(unsigned char usage, unsigned char modifiers, bool releaseAll) {
    impl_->BeginAction();
    try {
        if (!PressableUsage(usage)) throw std::invalid_argument("Unsupported focused-window key");
        if (modifiers & ~keys::kModifierMask) throw std::invalid_argument("Unsupported key modifier");
        for (const auto& report : keys::ShortcutReports({modifiers,usage})) impl_->Send("keyboard",report);
    } catch (...) { Stop(); throw; }
    if (releaseAll) Stop();
}
void NativeHidBackend::Type(const std::string& text,bool releaseAll) {
    impl_->BeginAction();
    try {
        // Check every character before the first report, so text is never cut short by one
        // that cannot be typed.
        // The text can be notification text (an app's name): its keystrokes are zeroed when this ends.
        std::vector<std::vector<keys::Stroke>> perChar;
        struct StrokeWipe { std::vector<std::vector<keys::Stroke>>& p;
            ~StrokeWipe() { for (auto& s : p) if (!s.empty()) SecureZeroMemory(s.data(), s.size() * sizeof(keys::Stroke)); } } strokeWipe{perChar};
        size_t totalStrokes = 0;
        for (size_t pos = 0; pos < text.size();) {
            const char32_t c = keys::NextUtf8(text, pos);
            std::vector<keys::Stroke> cs;
            if (!keys::CharStrokes(c, cs)) throw std::invalid_argument(keys::RefusalMessage(c));
            totalStrokes += cs.size();
            perChar.push_back(std::move(cs));
        }
        if (totalStrokes == 0 || totalStrokes > 80) throw std::invalid_argument("Type accepts 1..80 keystrokes");
        for (const auto& cs : perChar) {
            if (cs.size() == 2) {
                for (const auto& report : keys::TypingReports({cs[0]})) impl_->Send("keyboard", report);
                { std::lock_guard<std::mutex> lock(impl_->stateMutex); impl_->deadKeyPending = true; }
                for (const auto& report : keys::TypingReports({cs[1]})) impl_->Send("keyboard", report);
                { std::lock_guard<std::mutex> lock(impl_->stateMutex); impl_->deadKeyPending = false; }
            } else {
                for (const auto& report : keys::TypingReports(cs)) impl_->Send("keyboard", report);
            }
        }
    } catch (...) { Stop(); throw; }
    if(releaseAll)Stop(); // every keystroke already sent its keyboard-up report
}
void NativeHidBackend::Stop() {
    auto& s = *impl_;
    s.cancel = true;
    s.cancelCv.notify_all();
    Bytes absoluteRelease;
    bool clearDeadKey = false;
    {
        std::lock_guard<std::mutex> lock(s.stateMutex);
        s.enabled = false; s.values["keyboard"] = Bytes(8); s.values["mouse"] = Bytes(5);
        clearDeadKey = s.deadKeyPending;
        s.deadKeyPending = false;
        // A failed up notification still needs a release. Retain known XY rather
        // than assuming the last submitted report reached the phone.
        if(s.haveAbsolutePosition)absoluteRelease=AbsoluteButtons(s.values["absolute"],true,0);
    }
    if (!s.provider) return;
    // Release keyboard first (before absolute/mouse) so held modifiers or dead-key accents clear promptly.
    for (auto& pair : {std::make_pair("keyboard",8),std::make_pair("mouse",5)}) {
        std::string result = "submitted";
        bool wasBound;
        { std::lock_guard<std::mutex> lock(s.stateMutex); wasBound = !s.lastBound.empty(); }
        if (!wasBound) result = "not_bound";
        else try {
            s.Send(pair.first,Bytes(pair.second),true);
            if (clearDeadKey && std::string(pair.first) == "keyboard") {
                try {
                    s.Send("keyboard", Bytes{0,0,keys::kEscape,0,0,0,0,0}, true);
                    s.Send("keyboard", Bytes(8), true);
                } catch (...) { s.Diagnostic("release_deadkey", 0x80004005); }
            }
        } catch (hresult_error const& error) {
            std::ostringstream text; text << "error_0x" << std::hex << static_cast<uint32_t>(error.code()); result = text.str();
            s.Diagnostic(std::string("release_")+pair.first,static_cast<uint32_t>(error.code()));
        } catch (...) { result = "not_confirmed"; s.Diagnostic(std::string("release_")+pair.first,0x80004005); }
        { std::lock_guard<std::mutex> lock(s.stateMutex); s.lastRelease[pair.first] = result; }
    }
    if(!absoluteRelease.empty())try{s.Send("absolute",absoluteRelease,true);}
    catch(...){s.Diagnostic("release_absolute",0x80004005);}
}
void NativeHidBackend::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        if (impl_->closed) return;
        impl_->closed = true;
    }
    Stop(); impl_->StopAdvertising();
    for (auto it = impl_->unregister.rbegin(); it != impl_->unregister.rend(); ++it) {
        try { (*it)(); } catch (...) {}
    }
    impl_->unregister.clear();
    for (auto& peer : impl_->peerDevices) {
        try { peer.second.Close(); } catch (...) {}
    }
    impl_->peerDevices.clear();
    impl_->chars.clear();
}
