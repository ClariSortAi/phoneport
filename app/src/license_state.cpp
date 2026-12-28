#include "license_state.h"

#include <algorithm>

namespace store_license {
namespace {

constexpr int64_t kDay = 24 * 60 * 60;
// ExpirationDate for a license without a time limit is 31 December 9999; treat
// anything past 9000 as "no expiry".
constexpr int64_t kNoExpiry = 221845392000;  // 9000-01-01T00:00:00Z

}  // namespace

int64_t ApplyPreview(Answer& answer, int64_t savedStart, int64_t now) {
    if (!answer.unlimitedTrial || !answer.ok || !answer.fromStore || !answer.isTrial) return savedStart;
    int64_t start = answer.acquired;
    if (savedStart > 0 && (start <= 0 || savedStart < start)) start = savedStart;
    if (start <= 0 || start > now) start = now;
    answer.expires = start + kPreviewSeconds;
    return start;
}

bool IsUnlimitedTrial(const Answer& answer) {
    return answer.ok && answer.fromStore && answer.isActive && answer.isTrial &&
           (answer.expires >= kNoExpiry || answer.expires <= 0);
}

void ReadBase(Answer& answer, int64_t fullAcquired, int64_t firstAcquired, int64_t freeSince) {
    if (freeSince <= 0 || !answer.ok || !answer.fromStore || !answer.isActive || answer.isTrial) return;
    if (fullAcquired <= 0) {
        answer.baseUnknown = true;
        return;
    }
    if (fullAcquired < freeSince) return;  // bought while the app was paid
    // From here on a free download is the unlimited base trial under another name.
    answer.freeBase = answer.isTrial = answer.unlimitedTrial = true;
    answer.acquired = firstAcquired > 0 ? std::min(firstAcquired, fullAcquired) : fullAcquired;
}

void ResolveBase(Answer& answer, bool savedFree) {
    if (!answer.baseUnknown || !savedFree) return;
    answer.freeBase = answer.isTrial = answer.unlimitedTrial = true;
    answer.acquired = 0;  // the saved preview start applies
}

bool LifetimeIsAddOn(const Answer& answer, int64_t now, int64_t freeSince) {
    // Once the app is free, "buying" it would cost nothing and prove nothing.
    return answer.freeBase || (freeSince > 0 && now >= freeSince);
}

void ReadAddOn(Answer& answer, const std::wstring& token, bool active, int64_t until) {
    if (active && token == kLifetimeOffer) {
        answer.lifetime = true;  // a durable add-on has no end date
    }
    if (active && token == kMonthlyOffer && until > answer.monthlyUntil && until < kNoExpiry) {
        answer.monthlyUntil = until;
    }
}

State Map(const Answer& answer, int64_t now) {
    State state;
    if (!answer.ok) {
        state.kind = Kind::Full;  // no answer: never lock out someone who may have paid
        return state;
    }
    if (!answer.fromStore) {
        state.kind = Kind::NotStore;  // registered locally, not installed from the Store
        return state;
    }
    if (answer.lifetime || (answer.isActive && !answer.isTrial)) {
        state.kind = Kind::Full;
        return state;
    }
    if (answer.monthlyUntil > now) {
        state.kind = Kind::Full;
        state.monthly = true;
        return state;
    }
    if (!answer.isActive) {
        state.kind = Kind::Inactive;
        return state;
    }
    if (answer.unlimitedTrial && answer.expires > 0 && now >= answer.expires) {
        state.kind = Kind::Inactive;
        return state;
    }
    state.kind = Kind::Trial;
    if (answer.expires <= 0 || answer.expires >= kNoExpiry) {
        return state;  // days left unknown
    }
    const int64_t remaining = answer.expires - now;
    // The final 24 hours count as 0 ("Under 24 hours left", and the rating line stays quiet).
    state.daysLeft = remaining < kDay ? 0 : static_cast<int>((remaining + kDay - 1) / kDay);
    return state;
}

void Tracker::Record(const Answer& answer) {
    if (answer.ok) {
        last = answer;
    }
}

void Tracker::RecordPurchase(bool owned, Plan plan) {
    // A monthly checkout is never a permanent receipt. Wait for AddOnLicenses.
    purchased = purchased || (owned && plan == Plan::Lifetime);
}

State Tracker::Current(int64_t now) const {
    if (purchased || !last) {
        State full;
        full.kind = Kind::Full;
        return full;
    }
    State state = Map(*last, now);
    if (state.kind == Kind::Trial && last->expires > 0 && last->expires < kNoExpiry &&
        now >= last->expires + kTrialGrace) {
        state = State{};
        state.kind = Kind::Inactive;  // the Store's own end date, not its active flag, ends the trial
    }
    return state;
}

bool Tracker::TakeExpiryCheck(int64_t now) {
    if (purchased || !last || !last->fromStore || last->lifetime || (last->isActive && !last->isTrial)) return false;
    const bool renewal = last->monthlyUntil > 0 && last->monthlyUntil <= now + 10 * 60;
    const bool expired = last->monthlyUntil <= now &&
        last->isActive && last->expires > 0 && last->expires < kNoExpiry && now >= last->expires;
    if (!renewal && !expired) {
        return false;
    }
    // Guard against a backward wall-clock jump stalling checks indefinitely.
    if (now < nextExpiryCheck && nextExpiryCheck - now <= 10 * 60) {
        return false;
    }
    nextExpiryCheck = now + 10 * 60;
    return true;
}

bool Unlocked(Kind before, const Answer& answer) {
    return answer.ok && answer.fromStore && (answer.lifetime || (answer.isActive && !answer.isTrial)) &&
           (before == Kind::Trial || before == Kind::Inactive);
}

const char* KindName(Kind kind) {
    switch (kind) {
    case Kind::NotStore: return "not-store";
    case Kind::Full: return "full";
    case Kind::Trial: return "trial";
    case Kind::Inactive: return "inactive";
    }
    return "unknown";
}

std::optional<Answer> ParseSelfTest(const std::wstring& value, int64_t now) {
    Answer answer;
    answer.ok = true;
    answer.fromStore = true;
    if (value == L"monthly" || value == L"lapsed") {
        answer.isTrial = answer.isActive = answer.unlimitedTrial = true;
        answer.expires = now - kDay;
        answer.monthlyUntil = now + (value == L"monthly" ? 30 * kDay : -1);
        return answer;
    }
    if (value == L"preview") {
        answer.isTrial = answer.isActive = answer.unlimitedTrial = true;
        answer.acquired = now;
        answer.expires = now + kPreviewSeconds;
        return answer;
    }
    if (value == L"lifetime") {  // a free download with the lifetime add-on
        answer.isTrial = answer.isActive = answer.unlimitedTrial = answer.freeBase = true;
        answer.expires = now - kDay;
        answer.lifetime = true;
        return answer;
    }
    if (value == L"licensed") {
        answer.isActive = true;
        return answer;
    }
    if (value == L"expired") {
        answer.isTrial = true;
        answer.expires = now - kDay;
        return answer;
    }
    if (value == L"overdue") {
        answer.isActive = true;
        answer.isTrial = true;
        answer.expires = now - kDay;
        return answer;
    }
    const std::wstring prefix = L"trial:";
    if (value.size() <= prefix.size() || value.size() > prefix.size() + 3 || value.compare(0, prefix.size(), prefix) != 0 ||
        value.find_first_not_of(L"0123456789", prefix.size()) != std::wstring::npos) {
        return std::nullopt;
    }
    const int days = std::stoi(value.substr(prefix.size()));
    if (days < 1 || days > 365) {
        return std::nullopt;
    }
    answer.isActive = true;
    answer.isTrial = true;
    answer.expires = now + days * kDay;
    return answer;
}

}  // namespace store_license
