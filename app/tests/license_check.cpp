// LicenseCheck: what a Microsoft Store license answer means for the receiver
// (app/src/license_state.cpp), the --selftest-license parser, and when Help > Rate
// PhonePort… and its one-time line show (app/src/rating.h), the answer to iosctl's license
// query (app/src/iosctl_reply.h) and the support page's help links (app/src/help_link.h).
// No Store call, no window, no settings.

#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>

#include "help_link.h"
#include "iosctl_reply.h"
#include "license_state.h"
#include "rating.h"

namespace {

using store_license::Answer;
using store_license::Kind;
using store_license::Map;
using store_license::ParseSelfTest;

constexpr int64_t kDay = 24 * 60 * 60;
constexpr int64_t kNow = 1794000000;  // a fixed "now"; the mapping takes the clock as an argument

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL %s\n", what);
    }
}

Answer StoreAnswer(bool active, bool trial, int64_t expires) {
    Answer answer;
    answer.ok = true;
    answer.fromStore = true;
    answer.isActive = active;
    answer.isTrial = trial;
    answer.expires = expires;
    return answer;
}

void CheckPlans() {
    using namespace store_license;
    const int64_t end = kNow + 72 * 60 * 60;
    auto trial = StoreAnswer(true, true, 253402214400);
    trial.unlimitedTrial = IsUnlimitedTrial(trial);
    trial.acquired = kNow;
    Check(ApplyPreview(trial, 0, end + 1) == kNow && trial.expires == end,
          "delayed first launch uses the download time");
    Check(Map(trial, kNow).daysLeft == 3, "three days at acquisition");
    Check(Map(trial, end - 1).kind == Kind::Trial && Map(trial, end).kind == Kind::Inactive,
          "exact 72 hour boundary on the unlimited base");
    trial.acquired = end;
    Check(ApplyPreview(trial, kNow, end) == kNow && trial.expires == end, "an update cannot restart the clock");
    trial.acquired = 0;
    Check(ApplyPreview(trial, kNow, end) == kNow, "offline launch uses saved start");
    auto legacy = StoreAnswer(true, true, kNow + 7 * kDay);
    Check(!IsUnlimitedTrial(legacy) && ApplyPreview(legacy, 0, kNow) == 0 && legacy.expires == kNow + 7 * kDay,
          "keep a finite trial's original end date");
    ReadAddOn(trial, L"phoneport_monthly_other", true, end + kDay);
    ReadAddOn(trial, kMonthlyOffer, false, end + kDay);
    ReadAddOn(trial, kMonthlyOffer, true, 253402214400);
    Check(trial.monthlyUntil == 0, "ignore lookalikes, revoked or unbounded add-ons");
    Tracker tracker;
    tracker.Record(trial);
    tracker.RecordPurchase(true, Plan::Monthly);
    Check(!tracker.purchased && tracker.Current(end).kind == Kind::Inactive,
          "checkout alone does not grant a subscription or lifetime");
    ReadAddOn(trial, kMonthlyOffer, true, end + kDay);
    tracker.Record(trial);
    tracker.Record(Answer{});
    Check(tracker.Current(end).monthly && AllowsService(tracker.Current(end).kind), "active subscription survives a read error");
    Check(!tracker.TakeExpiryCheck(end) && tracker.TakeExpiryCheck(end + kDay - 60), "check renewal close to expiry");
    Check(tracker.Current(end + kDay).kind == Kind::Inactive, "lapsed subscription locks even on a stale active flag");
    ReadAddOn(trial, kMonthlyOffer, true, end + 2 * kDay);
    tracker.Record(trial);
    Check(tracker.Current(end + kDay).monthly, "renewal restores full access");
    trial.monthlyUntil = 0;
    tracker.Record(trial);
    Check(tracker.Current(end + kDay).kind == Kind::Inactive, "revocation is observed");
    auto paid = StoreAnswer(true, false, 0);
    ReadAddOn(paid, kMonthlyOffer, true, end);
    Check(!Map(paid, kNow).monthly && Map(paid, end).kind == Kind::Full, "lifetime always wins");
    Check(Map(*ParseSelfTest(L"monthly", kNow), kNow).monthly, "monthly self-test");
    Check(Map(*ParseSelfTest(L"lapsed", kNow), kNow).kind == Kind::Inactive, "lapsed self-test");
}

// The app after its Store price changes to free: a full license no longer proves a purchase.
void CheckFreeDownload() {
    using namespace store_license;
    const int64_t freeSince = kNow;
    const auto full = StoreAnswer(true, false, 253402214400);

    auto today = full;
    ReadBase(today, kNow + kDay, kNow + kDay, 0);
    Check(!today.freeBase && !today.baseUnknown && Map(today, kNow).kind == Kind::Full, "no change planned: a full license is a purchase");
    Check(!LifetimeIsAddOn(today, kNow + 400 * kDay, 0), "no change planned: the app itself is lifetime access");

    auto buyer = full;
    ReadBase(buyer, freeSince - 1, freeSince - 5 * kDay, freeSince);
    ResolveBase(buyer, true);
    Check(!buyer.freeBase && Map(buyer, kNow + 400 * kDay).kind == Kind::Full, "bought before the change: lifetime, whatever was saved");

    auto fresh = full;
    ReadBase(fresh, freeSince, freeSince, freeSince);
    Check(fresh.freeBase && ApplyPreview(fresh, 0, freeSince) == freeSince, "free download: the preview starts at the download");
    Check(Map(fresh, freeSince).kind == Kind::Trial && Map(fresh, freeSince).daysLeft == 3, "free download: three days");
    Check(Map(fresh, freeSince + 3 * kDay).kind == Kind::Inactive, "free download: locked after three days without a plan");
    Check(!Unlocked(Kind::Trial, fresh), "a free download is not thanked as a purchase");
    Check(LifetimeIsAddOn(fresh, freeSince), "free download: lifetime is the add-on");

    auto earlierTrial = full;
    ReadBase(earlierTrial, freeSince + kDay, freeSince - 10 * kDay, freeSince);
    ApplyPreview(earlierTrial, 0, freeSince + kDay);
    Check(Map(earlierTrial, freeSince + kDay).kind == Kind::Inactive, "an earlier trial does not start again as a free download");

    auto unlimited = StoreAnswer(true, true, 253402214400);
    ReadBase(unlimited, 0, 0, freeSince);
    Check(!unlimited.freeBase && !unlimited.baseUnknown, "a trial license is left as it is");
    Check(LifetimeIsAddOn(unlimited, freeSince, freeSince) && !LifetimeIsAddOn(unlimited, freeSince - 1, freeSince),
          "a trial buys the app before the change and the add-on after it");

    auto unknown = full;
    ReadBase(unknown, 0, 0, freeSince);
    auto offlineFree = unknown;
    ResolveBase(unknown, false);
    Check(unknown.baseUnknown && Map(unknown, kNow + 400 * kDay).kind == Kind::Full, "no date and nothing saved: never locked");
    ResolveBase(offlineFree, true);
    ApplyPreview(offlineFree, freeSince, freeSince + 4 * kDay);
    Check(Map(offlineFree, freeSince + 4 * kDay).kind == Kind::Inactive, "no date, known free download: the saved preview stands");

    auto owner = fresh;
    ReadAddOn(owner, L"phoneport_lifetime_other", true, 0);
    ReadAddOn(owner, kLifetimeOffer, false, 0);
    Check(!owner.lifetime, "ignore lookalike or inactive lifetime add-ons");
    ReadAddOn(owner, kLifetimeOffer, true, 253402214400);
    const auto state = Map(owner, freeSince + 400 * kDay);
    Check(state.kind == Kind::Full && !state.monthly, "lifetime add-on: full access without an end");
    Check(Unlocked(Kind::Inactive, owner), "lifetime add-on: thank-you");
    ReadAddOn(owner, kMonthlyOffer, true, freeSince + 30 * kDay);
    Check(!Map(owner, freeSince).monthly, "lifetime wins over a monthly plan");
    Tracker tracker;
    tracker.Record(owner);
    Check(!tracker.TakeExpiryCheck(freeSince + 400 * kDay), "lifetime add-on: no expiry checks");
    auto subscriber = fresh;
    ReadAddOn(subscriber, kMonthlyOffer, true, freeSince + 30 * kDay);
    Check(Map(subscriber, freeSince + 10 * kDay).monthly && Map(subscriber, freeSince + 30 * kDay).kind == Kind::Inactive,
          "free download with the monthly plan: full until it lapses");
    Check(Map(*ParseSelfTest(L"lifetime", kNow), kNow).kind == Kind::Full, "lifetime self-test");
}

void CheckMapping() {
    Check(Map(StoreAnswer(true, false, 253402214400), kNow).kind == Kind::Full, "active full license: full");
    Check(Map(StoreAnswer(true, false, 0), kNow).kind == Kind::Full, "active full license without expiry: full");

    const auto trial = Map(StoreAnswer(true, true, kNow + 7 * kDay), kNow);
    Check(trial.kind == Kind::Trial && trial.daysLeft == 7, "trial ending in exactly 7 days: 7 days left");
    Check(Map(StoreAnswer(true, true, kNow + 5 * kDay), kNow).daysLeft == 5, "trial ending in 5 days: 5");
    Check(Map(StoreAnswer(true, true, kNow + 5 * kDay + 1), kNow).daysLeft == 6, "5 days and a second: rounds up to 6");
    Check(Map(StoreAnswer(true, true, kNow + 6 * kDay - 1), kNow).daysLeft == 6, "a second short of 6 days: 6");
    Check(Map(StoreAnswer(true, true, kNow + kDay), kNow).daysLeft == 1, "exactly one day: 1");
    Check(Map(StoreAnswer(true, true, kNow + kDay - 1), kNow).daysLeft == 0, "under 24 hours left: 0 (ends today)");
    Check(Map(StoreAnswer(true, true, kNow + 1), kNow).daysLeft == 0, "one second left: 0 (ends today)");
    Check(Map(StoreAnswer(true, true, kNow), kNow).daysLeft == 0, "expiry now, still active: 0 (last day)");

    const auto pastActive = Map(StoreAnswer(true, true, kNow - kDay), kNow);
    Check(pastActive.kind == Kind::Trial && pastActive.daysLeft == 0,
          "expiry in the past but the Store still says active: trial, 0 days, not locked");
    const auto noExpiry = Map(StoreAnswer(true, true, 0), kNow);
    Check(noExpiry.kind == Kind::Trial && noExpiry.daysLeft == -1, "trial with zero expiry: days unknown");
    Check(Map(StoreAnswer(true, true, -11644473600), kNow).daysLeft == -1, "trial with the 1601 null date: days unknown");
    Check(Map(StoreAnswer(true, true, 253402214400), kNow).daysLeft == -1, "trial expiring in 9999: days unknown");

    Check(Map(StoreAnswer(false, true, kNow - kDay), kNow).kind == Kind::Inactive, "expired trial: inactive");
    Check(Map(StoreAnswer(false, false, 0), kNow).kind == Kind::Inactive, "license not active: inactive");
    Check(Map(StoreAnswer(false, true, kNow + 3 * kDay), kNow).kind == Kind::Inactive,
          "not active wins over a future expiry");

    // Fail open.
    Answer failed;  // the call threw or timed out
    Check(Map(failed, kNow).kind == Kind::Full, "no answer: full");
    Answer local = StoreAnswer(false, false, 0);
    local.fromStore = false;  // empty SkuStoreId: a package registered locally
    Check(Map(local, kNow).kind == Kind::NotStore, "license not issued by the Store: no licensing");
    Answer localTrial = StoreAnswer(true, true, kNow + kDay);
    localTrial.fromStore = false;
    Check(Map(localTrial, kNow).kind == Kind::NotStore, "trial flags without a Store SKU: no licensing");

    // Measured on a development PC: what GetAppLicenseAsync returns when the license
    // is not a real one. Neither may show licensing UI or stop the service.
    Answer registered = StoreAnswer(false, true, 253402214400);  // 9999-12-31, SkuStoreId ''
    registered.fromStore = false;
    Check(Map(registered, kNow).kind == Kind::NotStore,
          "locally registered package (active=0 trial=1 expires 9999 sku empty): no licensing");
    Answer unpackaged = StoreAnswer(true, false, 0);  // SkuStoreId ''
    unpackaged.fromStore = false;
    Check(Map(unpackaged, kNow).kind == Kind::NotStore, "unpackaged process (active=1 trial=0 sku empty): no licensing");
    Answer failedButActive = StoreAnswer(false, false, 0);
    failedButActive.ok = false;  // fields left over from a call that failed are not trusted
    Check(Map(failedButActive, kNow).kind == Kind::Full, "a failed call never locks, whatever its fields say");

    Check(store_license::AllowsService(Kind::NotStore) && store_license::AllowsService(Kind::Full) &&
              store_license::AllowsService(Kind::Trial) && !store_license::AllowsService(Kind::Inactive),
          "only inactive stops the service");
}

void CheckSelfTestParser() {
    const auto five = ParseSelfTest(L"trial:5", kNow);
    Check(five && Map(*five, kNow).kind == Kind::Trial && Map(*five, kNow).daysLeft == 5, "trial:5 maps to 5 days left");
    Check(five && Map(*five, kNow + 1).daysLeft == 5, "trial:5 read a second later: still 5");
    const auto one = ParseSelfTest(L"trial:1", kNow);
    Check(one && Map(*one, kNow).daysLeft == 1, "trial:1");
    Check(ParseSelfTest(L"trial:365", kNow).has_value(), "trial:365 accepted");
    const auto expired = ParseSelfTest(L"expired", kNow);
    Check(expired && Map(*expired, kNow).kind == Kind::Inactive, "expired maps to inactive");
    const auto overdue = ParseSelfTest(L"overdue", kNow);
    Check(overdue && overdue->isActive && overdue->isTrial && Map(*overdue, kNow).kind == Kind::Trial,
          "overdue is what the Store was seen to answer: active, trial, end date passed");
    const auto licensed = ParseSelfTest(L"licensed", kNow);
    Check(licensed && Map(*licensed, kNow).kind == Kind::Full, "licensed maps to full");
    for (const wchar_t* bad : {L"", L"trial", L"trial:", L"trial:0", L"trial:366", L"trial:1000", L"trial:-1",
                               L"trial:5x", L"trial: 5", L"TRIAL:5", L"Expired", L"license-expired", L"full"}) {
        std::string what = "rejects '";
        for (const wchar_t* c = bad; *c; ++c) what.push_back(static_cast<char>(*c));
        what += "'";
        Check(!ParseSelfTest(bad, kNow).has_value(), what.c_str());
    }
}

// The run's memory of Store answers: failed reads, a purchase, the clock moving on.
void CheckTracker() {
    using store_license::Tracker;
    using store_license::Unlocked;
    Answer failed;  // a read that threw or timed out

    Tracker none;
    none.Record(failed);
    Check(none.Current(kNow).kind == Kind::Full, "failed read with no earlier answer: full");

    Tracker trial;
    trial.Record(StoreAnswer(true, true, kNow + 5 * kDay));
    trial.Record(failed);
    const auto keptTrial = trial.Current(kNow);
    Check(keptTrial.kind == Kind::Trial && keptTrial.daysLeft == 5, "failed read after a trial: still the trial, 5 days");
    Check(!Unlocked(Kind::Trial, failed), "failed read after a trial: no thank-you");

    Tracker inactive;
    inactive.Record(StoreAnswer(false, true, kNow - kDay));
    inactive.Record(failed);
    Check(inactive.Current(kNow).kind == Kind::Inactive, "failed read after inactive: stays locked");

    Tracker full;
    full.Record(StoreAnswer(true, false, 0));
    full.Record(failed);
    Check(full.Current(kNow).kind == Kind::Full, "failed read after full: full");

    Tracker bought;
    bought.Record(StoreAnswer(false, true, kNow - kDay));
    bought.RecordPurchase(true);
    bought.Record(StoreAnswer(false, true, kNow - kDay));  // stale read right after the purchase
    Check(bought.Current(kNow).kind == Kind::Full, "purchase grace: a stale inactive read after Succeeded stays full");
    Check(bought.Current(kNow + 30 * kDay).kind == Kind::Full, "purchase grace lasts the run");
    Tracker cancelled;
    cancelled.Record(StoreAnswer(true, true, kNow + 2 * kDay));
    cancelled.RecordPurchase(false);
    Check(cancelled.Current(kNow).kind == Kind::Trial, "a purchase that was not completed changes nothing");

    Check(Unlocked(Kind::Trial, StoreAnswer(true, false, 0)), "real full answer after a trial: thank-you");
    Check(Unlocked(Kind::Inactive, StoreAnswer(true, false, 0)), "real full answer after locked: thank-you");
    Check(!Unlocked(Kind::Full, StoreAnswer(true, false, 0)), "full after full: no thank-you");
    Check(!Unlocked(Kind::Trial, StoreAnswer(true, true, kNow + kDay)), "trial after trial: no thank-you");
    Answer localFull = StoreAnswer(true, false, 0);
    localFull.fromStore = false;
    Check(!Unlocked(Kind::Trial, localFull), "an answer without a Store SKU never thanks");

    Tracker counting;
    counting.Record(StoreAnswer(true, true, kNow + 3 * kDay));
    Check(counting.Current(kNow).daysLeft == 3, "day count at the read: 3");
    Check(counting.Current(kNow + kDay).daysLeft == 2, "a day later, no new read: 2");
    Check(counting.Current(kNow + 3 * kDay - 60).daysLeft == 0, "a minute before expiry: 0 (ends today)");
    Check(!counting.TakeExpiryCheck(kNow + 3 * kDay - 1), "before the expiry: no Store check");
    const auto ended = counting.Current(kNow + 3 * kDay + 60);
    Check(ended.kind == Kind::Trial && ended.daysLeft == 0, "expiry passed on the local clock only: trial, ends today, not locked");
    Check(counting.TakeExpiryCheck(kNow + 3 * kDay + 60), "expiry passed: ask the Store");
    Check(!counting.TakeExpiryCheck(kNow + 3 * kDay + 120), "asked a minute ago: wait");
    Check(counting.TakeExpiryCheck(kNow + 3 * kDay + 10), "backward clock jump resets expiry-check throttle");
    counting.Record(failed);
    Check(counting.Current(kNow + 3 * kDay + 300).kind == Kind::Trial, "Store check failed: still a trial");
    Check(counting.TakeExpiryCheck(kNow + 3 * kDay + 60 + 600), "Store check failed: ask again after 10 minutes");
    counting.Record(StoreAnswer(false, true, kNow + 3 * kDay));
    Check(counting.Current(kNow + 3 * kDay + 700).kind == Kind::Inactive, "Store confirms the trial ended: locked");
    Check(!counting.TakeExpiryCheck(kNow + 4 * kDay), "after the Store's answer: no more checks");

    // Measured 2026-11-30: the Store kept answering active=1 trial=1 four days after the
    // trial's end date. The end date locks after kTrialGrace; the Store's flag does not hold it open.
    using store_license::kTrialGrace;
    const int64_t end = kNow + 3 * kDay;
    Tracker stale;
    stale.Record(StoreAnswer(true, true, end));
    Check(stale.Current(end + kTrialGrace - 1).kind == Kind::Trial, "inside the grace hour: still the trial");
    Check(stale.Current(end + kTrialGrace - 1).daysLeft == 0, "inside the grace hour: ends today");
    Check(stale.Current(end + kTrialGrace).kind == Kind::Inactive, "an hour past the end date: locked");
    Check(stale.TakeExpiryCheck(end + kTrialGrace), "locked by the date: the Store is still asked");
    stale.Record(StoreAnswer(true, true, end));  // the Store's stale answer, again
    Check(stale.Current(end + 4 * kDay).kind == Kind::Inactive, "the Store repeats active, trial: stays locked");
    Check(stale.TakeExpiryCheck(end + 4 * kDay), "days later: the Store is still asked every 10 minutes");
    Check(!store_license::AllowsService(stale.Current(end + 4 * kDay).kind), "locked by the date: the service stops");
    Check(Unlocked(stale.Current(end + 4 * kDay).kind, StoreAnswer(true, false, 0)),
          "bought while locked by the date: thank-you");
    stale.Record(StoreAnswer(true, false, 0));
    Check(stale.Current(end + 4 * kDay).kind == Kind::Full, "bought while locked by the date: full");
    Tracker extended;
    extended.Record(StoreAnswer(true, true, end));
    extended.Record(StoreAnswer(true, true, end + 7 * kDay));  // the Store moved the end date
    Check(extended.Current(end + 2 * kDay).kind == Kind::Trial, "a later end date from the Store: the trial goes on");
    Tracker failedLate;
    failedLate.Record(StoreAnswer(true, true, end));
    failedLate.Record(failed);
    Check(failedLate.Current(end + 2 * kDay).kind == Kind::Inactive, "a failed read does not hold an ended trial open");
    Tracker unlimited;
    unlimited.Record(StoreAnswer(true, true, 253402214400));
    Check(unlimited.Current(kNow + 400 * kDay).kind == Kind::Trial, "a trial without an end date never locks by the clock");
    Tracker paid;
    paid.Record(StoreAnswer(true, false, kNow - 30 * kDay));
    Check(paid.Current(kNow).kind == Kind::Full, "a bought copy never locks by a date");
    Tracker local;
    Answer localOverdue = StoreAnswer(true, true, kNow - 30 * kDay);
    localOverdue.fromStore = false;
    local.Record(localOverdue);
    Check(local.Current(kNow).kind == Kind::NotStore, "a copy the Store did not issue never locks by a date");
}

// Help > Rate PhonePort… and its one-time line (rating.h).
void CheckRating() {
    using rating::Nudge;
    using store_license::State;
    using store_license::Tracker;
    const int n = rating::kSessionsBeforeNudge;
    Check(n >= 2 && n <= 5, "several sessions, not one, before the line");
    Check(std::wstring(rating::kReviewUri) == L"ms-windows-store://review/?ProductId=9N62X9J9KVT8",
          "the review page is this product's Store ID");

    // Who sees the menu item.
    Check(rating::Offered(true, Kind::Full) && rating::Offered(true, Kind::Trial), "a Store copy, bought or trial: offered");
    Check(!rating::Offered(true, Kind::Inactive), "locked: not offered");
    Check(!rating::Offered(false, Kind::Full) && !rating::Offered(false, Kind::Trial) && !rating::Offered(false, Kind::NotStore),
          "not from the Store: not offered");
    Tracker none;
    Check(!none.FromStore(), "no read yet: not a Store copy");
    none.Record(Answer{});
    Check(!none.FromStore() && none.Current(kNow).kind == Kind::Full, "failed read: full (fail open) but not a Store copy");
    Tracker trial;
    trial.Record(StoreAnswer(true, true, kNow + 5 * kDay));
    Check(trial.FromStore(), "a Store trial is a Store copy");
    Tracker local;
    Answer registered = StoreAnswer(false, true, 253402214400);
    registered.fromStore = false;
    local.Record(registered);
    Check(!local.FromStore(), "a locally registered package is not a Store copy");
    Tracker bought;
    bought.RecordPurchase(true);
    Check(bought.FromStore(), "bought in this run: a Store copy");

    // Counting: once per mirror session, and only when control was used in it.
    Nudge nudge;
    Check(!nudge.Observe(false, false) && !nudge.Observe(true, false) && nudge.sessions == 0, "mirroring without control: no count");
    Check(!nudge.Observe(false, true) && nudge.sessions == 0, "focused without a mirror: no count");
    Check(nudge.Observe(true, true) && nudge.sessions == 1, "control used in a mirror: one session");
    Check(!nudge.Observe(true, true) && !nudge.Observe(true, false) && !nudge.Observe(true, true) && nudge.sessions == 1,
          "the same mirror, controlled again: still one");
    nudge.Observe(false, false);
    Check(nudge.Observe(true, true) && nudge.sessions == 2, "the next mirror with control: two");
    State full;
    full.kind = Kind::Full;
    Check(!nudge.Due(true, full, true), "before enough sessions: no line");
    nudge.Observe(false, false);
    nudge.Observe(true, true);
    Check(nudge.sessions == n, "third mirror with control: three");
    nudge.Observe(false, false);
    Check(!nudge.Observe(true, true) && nudge.sessions == n, "the count stops at the threshold (nothing more to save)");

    // When the line shows.
    Check(nudge.Due(true, full, true), "enough sessions, bought, quiet: the line");
    Check(!nudge.Due(false, full, true), "no menu item to point at: no line");
    Check(!nudge.Due(true, full, false), "status bar busy (confirmation, controlling, warning, full screen): wait");
    State trialDays;
    trialDays.kind = Kind::Trial;
    trialDays.daysLeft = 4;
    Check(nudge.Due(true, trialDays, true), "trial with days left: the line");
    State lastDay = trialDays;
    lastDay.daysLeft = 0;
    Check(!nudge.Due(true, lastDay, true), "trial's last day: no line");
    State locked;
    locked.kind = Kind::Inactive;
    Check(!nudge.Due(true, locked, true), "locked: never, even if the menu were offered");
    nudge.shown = true;
    Check(!nudge.Due(true, full, true), "shown once: never again");

    // Saved state from settings.ini read back.
    Nudge reloaded;
    reloaded.sessions = n;
    reloaded.shown = true;
    Check(!reloaded.Observe(true, true) && !reloaded.Due(true, full, true), "shown in an earlier run: no count, no line");

    // --selftest-rating
    const auto due = rating::ParseSelfTest(L"3");
    Check(due && due->sessions == 3 && !due->shown && due->Due(true, full, true), "selftest 3: the line is due");
    const auto zero = rating::ParseSelfTest(L"0");
    Check(zero && zero->sessions == 0 && !zero->Due(true, full, true), "selftest 0: no line");
    const auto shown = rating::ParseSelfTest(L"shown");
    Check(shown && shown->shown && !shown->Due(true, full, true), "selftest shown: no line");
    for (const wchar_t* bad : {L"", L"4", L"-1", L"03", L"three", L"Shown", L"due"}) {
        Check(!rating::ParseSelfTest(bad).has_value(), "selftest rating rejects a bad value");
    }
}

void CheckIosctlReply() {
    using iosctl_reply::License;
    const auto state = [](Kind kind, int days) {
        store_license::State value;
        value.kind = kind;
        value.daysLeft = days;
        return value;
    };
    const auto kindOf = [](uint64_t reply) { return (reply >> 8) & 0xFF; };
    const auto daysOf = [](uint64_t reply) { return reply & 0xFF; };
    // Bits 17 to 31 are reserved and zero.
    const auto tagged = [](uint64_t reply) { return (reply >> 32) == 0x5050304C && ((reply >> 17) & 0x7FFF) == 0; };
    const auto cannotBuy = [](uint64_t reply) { return ((reply >> 16) & 1) != 0; };

    Check(License(false, state(Kind::NotStore, -1), true) == 0x5050304C000001FFULL, "not a Store copy: kind 1, days 255");
    Check(License(false, state(Kind::Full, -1), true) == 0x5050304C000002FFULL, "bought: kind 2, days 255");
    Check(License(false, state(Kind::Trial, 5), true) == 0x5050304C00000305ULL, "trial with 5 days: kind 3, days 5");
    Check(License(false, state(Kind::Inactive, -1), true) == 0x5050304C000004FFULL, "trial ended: kind 4, days 255");
    Check(License(true, state(Kind::NotStore, -1), true) == 0x5050304C000000FFULL, "Store not answered yet: kind 0, days 255");
    Check(kindOf(License(true, state(Kind::Full, -1), true)) == 0, "fail-open Full without an answer: still pending");
    Check(daysOf(License(true, state(Kind::Trial, 3), true)) == 255, "pending: no days, whatever the state says");
    Check(daysOf(License(false, state(Kind::Trial, 0), true)) == 0, "trial ends today: days 0");
    Check(daysOf(License(false, state(Kind::Trial, 1), true)) == 1, "trial with 1 day: days 1");
    Check(daysOf(License(false, state(Kind::Trial, 254), true)) == 254, "trial with 254 days: days 254");
    Check(daysOf(License(false, state(Kind::Trial, 365), true)) == 254, "trial with 365 days: sent as 254");
    Check(daysOf(License(false, state(Kind::Trial, -1), true)) == 255, "trial with unknown days: days 255");
    Check(daysOf(License(false, state(Kind::Full, 4), true)) == 255, "days only for a trial");
    Check(License(false, state(Kind::Trial, 5), false) == 0x5050304C00010305ULL,
          "elevated trial with 5 days: bit 16 set, kind 3, days 5");
    Check(License(false, state(Kind::Inactive, -1), false) == 0x5050304C000104FFULL,
          "elevated copy whose trial ended: bit 16 set, kind 4");
    Check(!cannotBuy(License(false, state(Kind::Trial, 5), true)), "a copy that can offer Buy: bit 16 clear");
    for (bool pending : {false, true}) {
        for (bool canBuy : {false, true}) {
            for (Kind kind : {Kind::NotStore, Kind::Full, Kind::Trial, Kind::Inactive}) {
                const uint64_t reply = License(pending, state(kind, 7), canBuy);
                Check(tagged(reply), "every reply carries the PP0L tag and zero bits 17 to 31");
                Check(cannotBuy(reply) == !canBuy, "bit 16 is set exactly when the copy cannot offer Buy");
                Check(kindOf(reply) <= 4, "kind stays in bits 8 to 15");
            }
        }
    }
}

void CheckHelpLinks() {
    const std::wstring base = L"https://www.graniteai.co/PhonePort/Support";
    Check(help_link::Build(base, L"1.0.5", help_link::kNetworkPublic) ==
              L"https://www.graniteai.co/PhonePort/Support?v=1.0.5&s=network-public#network-public",
          "help link: version, step and the step's fragment, nothing else");
    Check(help_link::Build(base, L"1.0.5-rc.1", help_link::kConnected) ==
              L"https://www.graniteai.co/PhonePort/Support?v=1.0.5-rc.1&s=connected#connected",
          "help link keeps a version suffix");
    const std::wstring steps[] = {help_link::kAdapterMissing, help_link::kAdapterNoPeripheral, help_link::kNetworkPublic,
                                  help_link::kMirror,         help_link::kPair,                help_link::kChoosePhone,
                                  help_link::kTrialEnded,     help_link::kHelpMenu,            help_link::kConnected};
    const std::wstring expected[] = {L"adapter-missing", L"adapter-no-peripheral", L"network-public", L"mirror", L"pair",
                                     L"choose-phone",    L"trial-ended",           L"help-menu",      L"connected"};
    for (size_t i = 0; i < std::size(steps); ++i) {
        Check(steps[i] == expected[i], "help step name matches the support page's section id");
    }

    // A configured base URL with a query or a fragment of its own.
    Check(help_link::Build(L"https://example.org/Support?ref=pp", L"1.0.5", help_link::kPair) ==
              L"https://example.org/Support?ref=pp&v=1.0.5&s=pair#pair",
          "base with a query: joined with '&'");
    Check(help_link::Build(L"https://example.org/Support#top", L"1.0.5", help_link::kMirror) ==
              L"https://example.org/Support?v=1.0.5&s=mirror#mirror",
          "base with a fragment: the fragment is dropped before the query");
    Check(help_link::Build(L"https://example.org/Support?ref=pp#top", L"1.0.5", help_link::kTrialEnded) ==
              L"https://example.org/Support?ref=pp&v=1.0.5&s=trial-ended#trial-ended",
          "base with a query and a fragment");

    // The setup guide's links: the command ids are 41016 + these numbers, so the order is fixed.
    using help_link::GuidePlace;
    using help_link::GuideStep;
    Check(static_cast<int>(GuidePlace::Network) == 0 && static_cast<int>(GuidePlace::Adapter) == 1 &&
              static_cast<int>(GuidePlace::Mirror) == 2 && static_cast<int>(GuidePlace::Pair) == 3 &&
              static_cast<int>(GuidePlace::ChoosePhone) == 4 && static_cast<int>(GuidePlace::Count) == 5,
          "guide link order: network, adapter, mirror, pair, choose-phone");
    const wchar_t* const byPlace[] = {help_link::kNetworkPublic, help_link::kAdapterMissing, help_link::kMirror,
                                      help_link::kPair, help_link::kChoosePhone};
    for (int place = 0; place < static_cast<int>(GuidePlace::Count); ++place) {
        Check(std::wstring(GuideStep(static_cast<GuidePlace>(place), false)) == byPlace[place],
              "guide link number maps to its step name");
    }
    Check(std::wstring(GuideStep(GuidePlace::Adapter, true)) == help_link::kAdapterNoPeripheral,
          "adapter link without the peripheral role: adapter-no-peripheral");
    Check(std::wstring(GuideStep(GuidePlace::Network, true)) == help_link::kNetworkPublic,
          "the adapter answer changes only the adapter link");
    Check(std::wstring(GuideStep(GuidePlace::Count, false)) == help_link::kHelpMenu, "not a place: the support page's top");
}

}  // namespace

int main() {
    CheckPlans();
    CheckFreeDownload();
    CheckMapping();
    CheckSelfTestParser();
    CheckTracker();
    CheckRating();
    CheckIosctlReply();
    CheckHelpLinks();
    if (g_failures) {
        std::printf("LicenseCheck: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("LicenseCheck: all %d checks passed\n", g_checks);
    return 0;
}
