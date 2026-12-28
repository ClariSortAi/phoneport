// What the Microsoft Store's answer about this app's license means for the
// receiver. Pure: no Store calls, no clock of its own, no UI. store_license.cpp
// asks the Store; LicenseCheck tests this mapping.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace store_license {

enum class Plan { Lifetime, Monthly };
inline constexpr wchar_t kMonthlyOffer[] = L"phoneport_monthly";
inline constexpr wchar_t kLifetimeOffer[] = L"phoneport_lifetime";

// When the Store listing changes from a paid app with a trial to a free download, in Unix
// seconds (UTC). 0: no change is planned, and the app itself is the lifetime purchase.
// A full license acquired before this moment was paid for and stays lifetime access. One
// acquired at or after it is a free download, which gets the 3-day preview and then needs
// a plan. Set it no earlier than the moment the price really changes: a purchase of the
// paid app after this time would not be recognized. See packaging/msix/README.md.
inline constexpr int64_t kFreeSince = 0;

// The fields of Windows.Services.Store.StoreAppLicense the receiver uses.
struct Answer {
    bool ok = false;         // the Store returned a license; false when the call threw or timed out
    bool isActive = false;   // StoreAppLicense.IsActive
    bool isTrial = false;    // StoreAppLicense.IsTrial
    bool fromStore = false;  // StoreAppLicense.SkuStoreId is not empty: the Store issued this license
    int64_t expires = 0;     // StoreAppLicense.ExpirationDate in Unix seconds; 0 or less when missing
    int64_t acquired = 0;       // trial SKU acquisition, or MSIX installation when offline
    bool unlimitedTrial = false;  // Store permits launch even after the local preview ends
    int64_t monthlyUntil = 0;    // only an active, matching add-on can set this
    bool lifetime = false;       // the lifetime add-on is active
    bool freeBase = false;       // a free download, not a purchase of the once-paid app
    bool baseUnknown = false;    // full license, but the Store gave no date to tell those apart
};

constexpr int64_t kPreviewSeconds = 3 * 24 * 60 * 60;
// Keep the earliest observed start so a package update cannot restart the preview.
int64_t ApplyPreview(Answer& answer, int64_t savedStart, int64_t now);
bool IsUnlimitedTrial(const Answer& answer);
// Sorts a full license by the date it was acquired (0 when the Store did not say) and the
// earliest date this account got any license of the app. Only a known date at or after
// `freeSince` makes it a free download.
void ReadBase(Answer& answer, int64_t fullAcquired, int64_t firstAcquired, int64_t freeSince = kFreeSince);
// With no date from the Store, what an earlier read found (saved in the settings) stands.
// Without one either, the license counts as paid: never lock out someone who may have paid.
void ResolveBase(Answer& answer, bool savedFree);
// True when lifetime access is sold as the add-on; otherwise buying the app itself gives it.
bool LifetimeIsAddOn(const Answer& answer, int64_t now, int64_t freeSince = kFreeSince);
void ReadAddOn(Answer& answer, const std::wstring& token, bool active, int64_t until);

enum class Kind {
    NotStore,  // not installed from the Store, or no answer yet: no licensing UI
    Full,      // bought
    Trial,     // free trial, still running
    Inactive,  // the trial has ended: the Store says so, or its end date passed kTrialGrace ago
};

struct State {
    Kind kind = Kind::NotStore;
    int daysLeft = -1;  // Trial only: whole days left, rounded up; 0 on the last day; -1 when unknown
    bool monthly = false; // Full access backed by a renewable entitlement
};

// Fails open: missing Store answers never lock out a paying customer.
State Map(const Answer& answer, int64_t now);

// How long after a trial's own end date the Store may still call it active before PhonePort
// locks. Measured 2026-11-30: a copy left open kept getting active=1 trial=1 with an end date
// four days old, so the Store's active flag alone never ends a trial in a running app.
// Microsoft Learn ("Implement a trial version of your app"): a trial that expires while the
// app runs is the app's to handle. The Store is asked every 10 minutes in that hour, so a
// purchase is seen before the lock.
constexpr int64_t kTrialGrace = 60 * 60;

// What this run has learned from the Store. Pure: main.cpp keeps one, records each read
// and purchase outcome in it and asks it for the state to show.
struct Tracker {
    std::optional<Answer> last;    // the last read that succeeded (ok); failed reads are not kept
    bool purchased = false;        // a purchase came back Succeeded or AlreadyPurchased in this run
    int64_t nextExpiryCheck = 0;   // earliest time to ask the Store about a trial past its local expiry

    // A failed read changes nothing: the last successful answer stands.
    void Record(const Answer& answer);
    // Lifetime only. Succeeded or AlreadyPurchased: Full for the rest of the run, whatever later reads say,
    // because a read right after a purchase can still return the old license.
    void RecordPurchase(bool owned, Plan plan = Plan::Lifetime);
    // Full after a purchase or before any successful read; otherwise the last answer mapped
    // at `now`. A Store trial past its own end date stays a trial with 0 days left for
    // kTrialGrace, then it is Inactive, whatever the Store's active flag says.
    State Current(int64_t now) const;
    // True when the trial ended or a subscription is close to renewal, so
    // the Store must be asked; then again at most every 10 minutes until it answers otherwise.
    // This goes on after the lock: a purchase made in the Store app is then seen and unlocks.
    bool TakeExpiryCheck(int64_t now);
    // True when this copy came from the Store: a successful read had a Store SKU, or a
    // purchase went through in this run. A failed read, or none yet, is not proof.
    bool FromStore() const { return purchased || (last && last->fromStore); }
};

// True when `answer` should thank the buyer: a real Store answer with lifetime access,
// arriving while the app showed a real trial or a locked state.
bool Unlocked(Kind before, const Answer& answer);

// False only for Inactive: AirPlay and Bluetooth stay off.
inline bool AllowsService(Kind kind) {
    return kind != Kind::Inactive;
}

const char* KindName(Kind kind);

// --selftest-license <trial:N|preview|monthly|lapsed|lifetime|expired|overdue|licensed>: the answer the Store would give.
// N is 1 to 365 days. `overdue` is a trial the Store still calls active a day after its end
// date. Nothing else is accepted.
std::optional<Answer> ParseSelfTest(const std::wstring& value, int64_t now);

}  // namespace store_license
