// The Microsoft Store license, through Windows.Services.Store. Documentation this
// follows (Microsoft Learn, read 2026-11-13):
//   https://learn.microsoft.com/windows/uwp/monetize/implement-a-trial-version-of-your-app
//     StoreContext.GetDefault, GetAppLicenseAsync, OfflineLicensesChanged. A time-limited
//     trial that expired before launch does not launch: Windows shows its own dialog
//     offering the purchase. A trial that expires while the app runs is the app's to handle.
//   https://learn.microsoft.com/windows/uwp/monetize/in-app-purchases-and-trials
//     A Win32 app must call IInitializeWithWindow::Initialize on the StoreContext (header
//     shobjidl.h) or the context "will return inaccurate data or errors". An app the Store
//     does not know gets ExtendedError 0x803F6107. There is no license simulator for this
//     namespace: a real license needs the app published and installed from the Store once.
//     Not supported in elevated processes.
//   https://learn.microsoft.com/uwp/api/windows.services.store.storeproduct.requestpurchaseasync
//     "Important: This method must be called on the UI thread." An ErrorCode of 0x80070578
//     (ERROR_INVALID_WINDOW_HANDLE) means it was not, or that a desktop app did not set the
//     owner window with IInitializeWithWindow.
//   https://learn.microsoft.com/uwp/api/windows.services.store.storeapplicense
//     IsActive, IsTrial, ExpirationDate, SkuStoreId. TrialTimeRemaining applies only to
//     usage-limited trials, so it is not used.
//   https://learn.microsoft.com/uwp/api/windows.services.store.storeapplicense.expirationdate
//     Relative to the system clock; 31 December 9999 when there is no time limit.
//   https://learn.microsoft.com/uwp/api/windows.services.store.storecontext.getstoreproductforcurrentappasync
//   https://learn.microsoft.com/uwp/api/windows.services.store.storecontext.requestrateandreviewappasync
//     (read 2026-11-16) Windows 10, version 1809 (10.0.17763.0), StoreContract v4. "This
//     method must be called on the UI thread." "In-app rate and review functionality is not
//     supported in elevated applications." 0x80070578 has the same meaning as for purchases:
//     the wrong thread, or a desktop app that did not set the owner window.
//   https://learn.microsoft.com/uwp/api/windows.services.store.storerateandreviewstatus
//     Succeeded 0, CanceledByUser 1, NetworkError 2, Error 3.
//
// License reads run on this file's own thread (multi-threaded apartment) and are posted
// to the window as events. The purchase runs on the window's thread, as Learn requires,
// and never blocks it: each step finishes in a completion handler that queues an event
// and posts to the window. Any failure is logged and reported as "no answer"; what that
// means is decided by store_license::Tracker (license_state.cpp).

#include "store_license.h"

#include <unknwn.h>
#include <appmodel.h>
#include <shobjidl_core.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.h>
#include <ctime>
#include <winrt/Windows.Services.Store.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>

#include "log.h"
#include "package_info.h"

namespace store_license {
namespace {

using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::IAsyncOperation;
using winrt::Windows::Services::Store::StoreAppLicense;
using winrt::Windows::Services::Store::StoreContext;
using winrt::Windows::Services::Store::StoreProduct;
using winrt::Windows::Services::Store::StoreProductResult;
using winrt::Windows::Services::Store::StoreProductQueryResult;
using winrt::Windows::Services::Store::StoreDurationUnit;
using winrt::Windows::Services::Store::StorePurchaseResult;
using winrt::Windows::Services::Store::StorePurchaseStatus;
using winrt::Windows::Services::Store::StoreRateAndReviewResult;
using winrt::Windows::Services::Store::StoreRateAndReviewStatus;
using Clock = std::chrono::steady_clock;

constexpr int32_t kNotKnownToStore = static_cast<int32_t>(0x803F6107);
constexpr std::chrono::seconds kLicenseTimeout{15};
// How long closing PhonePort waits for the reader thread before leaving it behind.
constexpr std::chrono::seconds kQuitTimeout{3};
// After a purchase, the Store's own license can lag behind its purchase answer.
constexpr int kRereadAfterPurchase[] = {2, 10, 30};

enum class Task { Refresh, Quit };

unsigned long Code(const winrt::hresult_error& error) {
    return static_cast<unsigned long>(static_cast<int32_t>(error.code()));
}

// State shared with the reader thread and with completion handlers, which can run on
// any thread and after Stop: they hold this, never the StoreLicense.
struct Shared {
    HWND window = nullptr;
    UINT message = 0;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Task> tasks;
    std::vector<Clock::time_point> later;  // scheduled re-reads
    std::vector<Event> events;
    winrt::agile_ref<StoreProduct> product;  // looked up for a purchase; started on the window's thread
    bool productReady = false;
    bool closed = false;  // Stop ran: nothing is queued or posted any more
    std::atomic<bool> quitting{false};
    bool readerDone = false;  // the reader thread left its loop; Stop waits for this, with a limit
    std::condition_variable done;

    void Notify() {
        if (quitting.load(std::memory_order_acquire)) return;
        if (!PostMessageW(window, message, 0, 0) && !quitting.load(std::memory_order_acquire)) {
            LOGW("[STORE] could not notify the window (error %lu)", GetLastError());
        }
    }
    void Push(const Event& event) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            events.push_back(event);
        }
        Notify();
    }
    void Offer(const StoreProduct& item) {
        auto ref = winrt::make_agile(item);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            product = std::move(ref);
            productReady = true;
        }
        Notify();
    }
    void PushPurchase(Purchase outcome) {
        Event event;
        event.type = Event::Type::Purchase;
        event.outcome = outcome;
        Push(event);
    }
    void PushRating(Rating outcome) {
        Event event;
        event.type = Event::Type::Rating;
        event.rating = outcome;
        Push(event);
    }
    void Enqueue(Task task) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed && task != Task::Quit) return;
            tasks.push_back(task);
        }
        wake.notify_one();
    }
    void Schedule(std::chrono::seconds delay) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            later.push_back(Clock::now() + delay);
        }
        wake.notify_one();
    }
};

}  // namespace

bool HasPackageIdentity() {
    return package_info::HasIdentity();
}

bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        LOGW("[STORE] could not open the process token (error %lu); assuming not elevated", GetLastError());
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    const DWORD error = ok ? 0 : GetLastError();
    CloseHandle(token);
    if (!ok) {
        LOGW("[STORE] could not read the token elevation (error %lu); assuming not elevated", error);
        return false;
    }
    return elevation.TokenIsElevated != 0;
}

const char* PurchaseName(Purchase outcome) {
    switch (outcome) {
    case Purchase::Succeeded: return "succeeded";
    case Purchase::AlreadyPurchased: return "already-purchased";
    case Purchase::NotPurchased: return "not-purchased";
    case Purchase::NetworkError: return "network-error";
    case Purchase::ServerError: return "server-error";
    case Purchase::NotListed: return "not-listed";
    case Purchase::Failed: return "failed";
    }
    return "unknown";
}

const char* RatingName(Rating outcome) {
    switch (outcome) {
    case Rating::Succeeded: return "succeeded";
    case Rating::Canceled: return "canceled";
    case Rating::NetworkError: return "network-error";
    case Rating::Failed: return "failed";
    }
    return "unknown";
}

struct StoreLicense::Impl {
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    bool simulated = false;
    std::thread worker;
    // Window thread only.
    bool buying = false;
    Plan buyingPlan = Plan::Lifetime;
    IAsyncOperation<StoreProductQueryResult> addOns{nullptr};
    bool rating = false;
    StoreContext purchaseContext{nullptr};  // also opens the rating dialog
    IAsyncOperation<StoreProductResult> lookup{nullptr};
    IAsyncOperation<StorePurchaseResult> request{nullptr};
    IAsyncOperation<StoreRateAndReviewResult> rateRequest{nullptr};

    // A context of the window's thread, owned by the window, for the dialogs. Throws.
    void EnsureDialogContext() {
        if (!purchaseContext) {
            StoreContext context = StoreContext::GetDefault();
            winrt::check_hresult(context.as<::IInitializeWithWindow>()->Initialize(shared->window));
            purchaseContext = context;
        }
    }

    // The reader thread's functions take the shared state as an argument and never touch
    // this object: Stop can leave the thread behind (see there), and it may outlive `this`.
    static void PushLicense(Shared& state, const Answer& answer) {
        Event event;
        event.type = Event::Type::License;
        event.answer = answer;
        state.Push(event);
    }

    // Blocks the reader thread until the read finishes; closing PhonePort cancels it.
    template <typename Operation>
    static bool Wait(Shared& state, const Operation& operation, std::chrono::milliseconds limit) {
        const auto deadline = Clock::now() + limit;
        while (operation.Status() == AsyncStatus::Started) {
            if (state.quitting || Clock::now() > deadline) {
                operation.Cancel();
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return true;
    }

    // When this account got the app, as the Store's collection records it. 0: not known.
    struct Dates {
        int64_t full = 0;   // earliest full license: a purchase or a free download
        int64_t first = 0;  // earliest license of any kind, trials included
    };
    static Dates AcquiredDates(Shared& state, const StoreContext& context) {
        Dates dates;
        const auto earliest = [](int64_t& kept, int64_t found) {
            if (found > 0 && (kept <= 0 || found < kept)) kept = found;
        };
        try {
            const auto op = context.GetStoreProductForCurrentAppAsync();
            if (Wait(state, op, std::chrono::seconds(3))) {
                const auto result = op.GetResults();
                winrt::check_hresult(result.ExtendedError());
                if (const auto product = result.Product()) {
                    for (const auto& sku : product.Skus()) {
                        if (!sku.IsInUserCollection()) continue;
                        if (const auto data = sku.CollectionData()) {
                            const int64_t start = winrt::clock::to_time_t(data.AcquiredDate());
                            earliest(dates.first, start);
                            if (!sku.IsTrial()) earliest(dates.full, start);
                        }
                    }
                }
            }
        } catch (const winrt::hresult_error& error) {
            LOGW("[STORE] acquisition lookup failed (0x%08lX)", Code(error));
        } catch (const std::exception& error) {
            LOGW("[STORE] acquisition lookup failed (%s)", error.what());
        }
        return dates;
    }

    // The unlimited base trial keeps Windows willing to launch the app. The
    // preview starts at acquisition, even if PhonePort is opened days later.
    static int64_t TrialStart(Shared& state, const StoreContext& context) {
        if (const int64_t first = AcquiredDates(state, context).first; first > 0) return first;
        LOGW("[STORE] no trial acquisition date; using package install date");
        try {
            return winrt::clock::to_time_t(winrt::Windows::ApplicationModel::Package::Current().InstalledDate());
        } catch (const winrt::hresult_error& error) {
            LOGW("[STORE] package install date unavailable (0x%08lX)", Code(error));
        } catch (const std::exception& error) {
            LOGW("[STORE] package install date unavailable (%s)", error.what());
        }
        return 0;
    }

    static Answer ReadLicense(Shared& state, const StoreContext& context) {
        Answer answer;
        if (!context || state.quitting.load(std::memory_order_acquire)) {
            return answer;  // the reason was logged when the context failed
        }
        try {
            const auto operation = context.GetAppLicenseAsync();
            if (!Wait(state, operation, kLicenseTimeout)) {
                if (!state.quitting.load(std::memory_order_acquire)) {
                    LOGW("[STORE] GetAppLicenseAsync timed out; keeping the last answer");
                }
                return answer;
            }
            const StoreAppLicense license = operation.GetResults();
            if (!license) {
                if (!state.quitting.load(std::memory_order_acquire)) {
                    LOGW("[STORE] GetAppLicenseAsync returned no license; keeping the last answer");
                }
                return answer;
            }
            answer.isActive = license.IsActive();
            answer.isTrial = license.IsTrial();
            const winrt::hstring sku = license.SkuStoreId();
            answer.fromStore = !sku.empty();
            answer.expires = static_cast<int64_t>(winrt::clock::to_time_t(license.ExpirationDate()));
            // An add-on may outlast the preview. A purchase of the app itself always wins.
            if (answer.fromStore) {
                for (const auto& entry : license.AddOnLicenses()) {
                    const auto item = entry.Value();
                    ReadAddOn(answer, item.InAppOfferToken().c_str(), item.IsActive(),
                              static_cast<int64_t>(winrt::clock::to_time_t(item.ExpirationDate())));
                }
            }
            answer.ok = true;
            answer.unlimitedTrial = IsUnlimitedTrial(answer);
            if (kFreeSince > 0 && answer.fromStore && answer.isActive && !answer.isTrial) {
                const Dates dates = AcquiredDates(state, context);
                ReadBase(answer, dates.full, dates.first);
                LOGI("[STORE] full license: %s", answer.baseUnknown ? "no acquisition date"
                                                 : answer.freeBase  ? "free download"
                                                                    : "bought");
            } else if (answer.unlimitedTrial) {
                answer.acquired = TrialStart(state, context);
            }
            if (!state.quitting.load(std::memory_order_acquire)) {
                LOGI("[STORE] license: active=%d trial=%d sku=%ls expires=%lld", answer.isActive ? 1 : 0,
                     answer.isTrial ? 1 : 0, sku.empty() ? L"(none)" : sku.c_str(), static_cast<long long>(answer.expires));
            }
        } catch (const winrt::hresult_error& error) {
            if (!state.quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] GetAppLicenseAsync failed (0x%08lX: %ls); keeping the last answer", Code(error),
                     error.message().c_str());
            }
            answer = Answer{};
        } catch (const std::exception& error) {
            if (!state.quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] GetAppLicenseAsync failed (%s); keeping the last answer", error.what());
            }
            answer = Answer{};
        }
        return answer;
    }

    // The reader thread. It owns `state`, not the StoreLicense (see PushLicense).
    static void Loop(const std::shared_ptr<Shared> state) {
        struct DoneGuard {
            std::shared_ptr<Shared> s;
            ~DoneGuard() {
                {
                    std::lock_guard<std::mutex> lock(s->mutex);
                    s->readerDone = true;
                }
                s->done.notify_all();
            }
        } doneGuard{state};

        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error& error) {
            if (!state->quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] COM could not start on license thread (0x%08lX); no license reads in this run", Code(error));
            }
            return;
        } catch (const std::exception& error) {
            if (!state->quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] COM could not start on license thread (%s); no license reads in this run", error.what());
            }
            return;
        }
        StoreContext context{nullptr};
        try {
            context = StoreContext::GetDefault();
            // A desktop app names the window that owns the Store's dialogs before any call.
            winrt::check_hresult(context.as<::IInitializeWithWindow>()->Initialize(state->window));
            context.OfflineLicensesChanged([state](const StoreContext&, const winrt::Windows::Foundation::IInspectable&) {
                if (state->quitting.load(std::memory_order_acquire)) return;
                LOGI("[STORE] the Store reports a license change");
                state->Enqueue(Task::Refresh);
            });
        } catch (const winrt::hresult_error& error) {
            if (!state->quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] no StoreContext (0x%08lX: %ls); no license reads in this run", Code(error), error.message().c_str());
            }
            context = nullptr;
        } catch (const std::exception& error) {
            if (!state->quitting.load(std::memory_order_acquire)) {
                LOGW("[STORE] no StoreContext (%s); no license reads in this run", error.what());
            }
            context = nullptr;
        }
        for (;;) {
            Task task = Task::Quit;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                for (;;) {
                    if (state->quitting.load(std::memory_order_acquire)) {
                        task = Task::Quit;
                        break;
                    }
                    if (!state->tasks.empty()) {
                        task = state->tasks.front();
                        state->tasks.pop_front();
                        break;
                    }
                    // A scheduled re-read that is due becomes a task.
                    const auto now = Clock::now();
                    const auto due = std::find_if(state->later.begin(), state->later.end(), [&](auto at) { return at <= now; });
                    if (due != state->later.end()) {
                        state->later.erase(due);
                        task = Task::Refresh;
                        break;
                    }
                    if (state->later.empty()) {
                        state->wake.wait(lock);
                    } else {
                        state->wake.wait_until(lock, *std::min_element(state->later.begin(), state->later.end()));
                    }
                }
            }
            if (task == Task::Quit || state->quitting.load(std::memory_order_acquire)) {
                break;
            }
            PushLicense(*state, ReadLicense(*state, context));
        }
        // PhonePort is closing. The Store objects are abandoned, not released, and the event
        // stays subscribed. Seen 2026-11-30 in a dump of 1.0.2: unsubscribing waited inside
        // Windows.ApplicationModel.Store for a license notification in flight, and that
        // notification waited for a lock the unsubscribe held. The window was gone, the
        // process never ended, and PhonePort could not be opened again. The process ends
        // right after this; Windows frees what is left.
        (void)winrt::detach_abi(context);
    }

    // Window thread: the product is known, open the Store's purchase dialog.
    void StartPurchaseDialog(const StoreProduct& product) {
        const std::shared_ptr<Shared> state = shared;
        try {
            LOGI("[STORE] opening the purchase dialog for %ls", product.StoreId().c_str());
            request = product.RequestPurchaseAsync();
            request.Completed([state](const IAsyncOperation<StorePurchaseResult>& operation, AsyncStatus status) {
                if (state->quitting.load(std::memory_order_acquire)) return;
                Purchase outcome = Purchase::Failed;
                try {
                    if (status == AsyncStatus::Completed) {
                        const auto result = operation.GetResults();
                        const auto purchase = result.Status();
                        LOGI("[STORE] purchase status %d (extended 0x%08lX)", static_cast<int>(purchase),
                             static_cast<unsigned long>(result.ExtendedError()));
                        switch (purchase) {
                        case StorePurchaseStatus::Succeeded: outcome = Purchase::Succeeded; break;
                        case StorePurchaseStatus::AlreadyPurchased: outcome = Purchase::AlreadyPurchased; break;
                        case StorePurchaseStatus::NotPurchased: outcome = Purchase::NotPurchased; break;
                        case StorePurchaseStatus::NetworkError: outcome = Purchase::NetworkError; break;
                        case StorePurchaseStatus::ServerError: outcome = Purchase::ServerError; break;
                        }
                    } else {
                        const unsigned long code = status == AsyncStatus::Error
                                                       ? static_cast<unsigned long>(static_cast<int32_t>(operation.ErrorCode()))
                                                       : 0;
                        LOGW("[STORE] purchase dialog ended with status %d (0x%08lX)", static_cast<int>(status), code);
                    }
                } catch (const winrt::hresult_error& error) {
                    LOGW("[STORE] purchase failed (0x%08lX: %ls)", Code(error), error.message().c_str());
                } catch (const std::exception& error) {
                    LOGW("[STORE] purchase failed (%s)", error.what());
                }
                state->PushPurchase(outcome);
                if (outcome == Purchase::Succeeded || outcome == Purchase::AlreadyPurchased) {
                    for (int seconds : kRereadAfterPurchase) state->Schedule(std::chrono::seconds(seconds));
                } else {
                    state->Enqueue(Task::Refresh);
                }
            });
        } catch (const winrt::hresult_error& error) {
            LOGW("[STORE] the purchase dialog could not open (0x%08lX: %ls)", Code(error), error.message().c_str());
            state->PushPurchase(Purchase::Failed);
        } catch (const std::exception& error) {
            LOGW("[STORE] the purchase dialog could not open (%s)", error.what());
            state->PushPurchase(Purchase::Failed);
        }
    }
};

StoreLicense::StoreLicense() : impl_(std::make_unique<Impl>()) {}

StoreLicense::~StoreLicense() {
    Stop();
}

void StoreLicense::Start(HWND window, UINT message, const std::optional<Answer>& simulated) {
    Impl& s = *impl_;
    if (s.worker.joinable() || s.simulated) {
        return;
    }
    s.shared->window = window;
    s.shared->message = message;
    if (simulated) {
        s.simulated = true;
        LOGI("[STORE] self-test: simulated license, no Store call");
        Impl::PushLicense(*s.shared, *simulated);
        return;
    }
    s.shared->tasks.push_back(Task::Refresh);
    s.worker = std::thread([state = s.shared] { Impl::Loop(state); });
}

bool StoreLicense::Buy(Plan plan, bool lifetimeAddOn) {
    Impl& s = *impl_;
    if (s.buying || (!s.simulated && !s.worker.joinable())) return false;
    s.buying = true;
    s.buyingPlan = plan;
    if (s.simulated) {
        LOGI("[STORE] self-test: purchase simulated as succeeded");
        s.shared->PushPurchase(Purchase::Succeeded);
        Answer bought;
        bought.ok = bought.isActive = bought.fromStore = true;
        if (plan == Plan::Monthly) {
            bought.isTrial = bought.unlimitedTrial = true;
            bought.expires = std::time(nullptr) - 86400;
            bought.monthlyUntil = std::time(nullptr) + 30 * 86400;
        }
        Impl::PushLicense(*s.shared, bought);
        return true;
    }
    const std::shared_ptr<Shared> state = s.shared;
    try {
        s.EnsureDialogContext();
        if (plan == Plan::Monthly || lifetimeAddOn) {
            // Store subscriptions are Durable products. Never fall back to the app
            // purchase if the plan is missing, unlisted or has a different period.
            s.addOns = s.purchaseContext.GetAssociatedStoreProductsAsync(
                std::vector<winrt::hstring>{L"Durable"});
            s.addOns.Completed([state, plan](const IAsyncOperation<StoreProductQueryResult>& op, AsyncStatus status) {
                if (state->quitting.load(std::memory_order_acquire)) return;
                try {
                    if (status == AsyncStatus::Completed) {
                        const auto result = op.GetResults();
                        winrt::check_hresult(result.ExtendedError());
                        for (const auto& entry : result.Products()) {
                            const auto product = entry.Value();
                            if (product.InAppOfferToken() != (plan == Plan::Monthly ? kMonthlyOffer : kLifetimeOffer)) continue;
                            for (const auto& sku : product.Skus()) {
                                if (plan == Plan::Lifetime) {
                                    if (sku.IsSubscription() || sku.IsTrial()) continue;
                                    state->Offer(product);
                                    return;
                                }
                                if (!sku.IsSubscription()) continue;
                                const auto terms = sku.SubscriptionInfo();
                                if (terms && terms.BillingPeriodUnit() == StoreDurationUnit::Month &&
                                    terms.BillingPeriod() == 1 && !terms.HasTrialPeriod()) {
                                    state->Offer(product);
                                    return;
                                }
                            }
                        }
                        LOGW("[STORE] %s plan unavailable or unexpected terms", plan == Plan::Monthly ? "monthly" : "lifetime");
                        state->PushPurchase(Purchase::NotListed);
                        return;
                    }
                    LOGW("[STORE] plan lookup ended with status %d", static_cast<int>(status));
                } catch (const winrt::hresult_error& error) {
                    LOGW("[STORE] plan lookup failed (0x%08lX)", Code(error));
                } catch (const std::exception& error) {
                    LOGW("[STORE] plan lookup failed (%s)", error.what());
                }
                state->PushPurchase(Purchase::Failed);
            });
            return true;
        }
        s.lookup = s.purchaseContext.GetStoreProductForCurrentAppAsync();
        s.lookup.Completed([state](const IAsyncOperation<StoreProductResult>& operation, AsyncStatus status) {
            if (state->quitting.load(std::memory_order_acquire)) return;
            Purchase failure = Purchase::Failed;
            try {
                if (status == AsyncStatus::Completed) {
                    const auto result = operation.GetResults();
                    const int32_t error = result.ExtendedError();
                    if (error == 0 && result.Product()) {
                        state->Offer(result.Product());
                        return;
                    }
                    LOGW("[STORE] this app's Store listing could not be read (0x%08lX)", static_cast<unsigned long>(error));
                    failure = error == kNotKnownToStore ? Purchase::NotListed : Purchase::Failed;
                } else {
                    const unsigned long code = status == AsyncStatus::Error
                                                   ? static_cast<unsigned long>(static_cast<int32_t>(operation.ErrorCode()))
                                                   : 0;
                    LOGW("[STORE] GetStoreProductForCurrentAppAsync ended with status %d (0x%08lX)", static_cast<int>(status), code);
                    failure = Purchase::Failed;
                }
            } catch (const winrt::hresult_error& error) {
                LOGW("[STORE] this app's Store listing could not be read (0x%08lX: %ls)", Code(error), error.message().c_str());
            } catch (const std::exception& error) {
                LOGW("[STORE] this app's Store listing could not be read (%s)", error.what());
            }
            state->PushPurchase(failure);
            state->Enqueue(Task::Refresh);
        });
    } catch (const winrt::hresult_error& error) {
        LOGW("[STORE] the purchase could not start (0x%08lX: %ls)", Code(error), error.message().c_str());
        state->PushPurchase(Purchase::Failed);
    } catch (const std::exception& error) {
        LOGW("[STORE] the purchase could not start (%s)", error.what());
        state->PushPurchase(Purchase::Failed);
    }
    return true;
}

RateStart StoreLicense::Rate() {
    Impl& s = *impl_;
    if (s.simulated) {
        // main.cpp answers a self-test itself; this is the second guard: never the real dialog.
        LOGI("[STORE] self-test: rating simulated, no Store call");
        s.shared->PushRating(Rating::Canceled);
        return RateStart::Started;
    }
    if (s.rating) {
        return RateStart::AlreadyOpen;
    }
    if (!s.worker.joinable()) {
        LOGW("[STORE] this run does not ask the Store; no rating dialog");
        return RateStart::Unavailable;
    }
    const std::shared_ptr<Shared> state = s.shared;
    try {
        s.EnsureDialogContext();
        LOGI("[STORE] opening the rating dialog");
        s.rateRequest = s.purchaseContext.RequestRateAndReviewAppAsync();
        s.rating = true;
        s.rateRequest.Completed([state](const IAsyncOperation<StoreRateAndReviewResult>& operation, AsyncStatus status) {
            if (state->quitting.load(std::memory_order_acquire)) return;
            Rating outcome = Rating::Failed;
            try {
                if (status == AsyncStatus::Completed) {
                    const auto result = operation.GetResults();
                    const auto answer = result.Status();
                    LOGI("[STORE] rating status %d (extended 0x%08lX, updated %d): %ls", static_cast<int>(answer),
                         static_cast<unsigned long>(result.ExtendedError()), result.WasUpdated() ? 1 : 0,
                         result.ExtendedJsonData().c_str());
                    switch (answer) {
                    case StoreRateAndReviewStatus::Succeeded: outcome = Rating::Succeeded; break;
                    case StoreRateAndReviewStatus::CanceledByUser: outcome = Rating::Canceled; break;
                    case StoreRateAndReviewStatus::NetworkError: outcome = Rating::NetworkError; break;
                    case StoreRateAndReviewStatus::Error: outcome = Rating::Failed; break;
                    }
                } else {
                    const unsigned long code = status == AsyncStatus::Error
                                                   ? static_cast<unsigned long>(static_cast<int32_t>(operation.ErrorCode()))
                                                   : 0;
                    LOGW("[STORE] rating dialog ended with status %d (0x%08lX)", static_cast<int>(status), code);
                }
            } catch (const winrt::hresult_error& error) {
                LOGW("[STORE] rating failed (0x%08lX: %ls)", Code(error), error.message().c_str());
            } catch (const std::exception& error) {
                LOGW("[STORE] rating failed (%s)", error.what());
            }
            state->PushRating(outcome);
        });
    } catch (const winrt::hresult_error& error) {
        LOGW("[STORE] the rating dialog could not open (0x%08lX: %ls)", Code(error), error.message().c_str());
        s.rating = false;
        s.rateRequest = nullptr;
        return RateStart::Unavailable;
    } catch (const std::exception& error) {
        LOGW("[STORE] the rating dialog could not open (%s)", error.what());
        s.rating = false;
        s.rateRequest = nullptr;
        return RateStart::Unavailable;
    }
    return RateStart::Started;
}

bool StoreLicense::SimulateExpiry() {
    Impl& s = *impl_;
    if (!s.simulated) {
        return false;
    }
    LOGI("[STORE] self-test: the trial runs out now");
    Answer ended;
    ended.ok = ended.isTrial = ended.fromStore = true;
    ended.isActive = false;
    Impl::PushLicense(*s.shared, ended);
    return true;
}

void StoreLicense::Refresh() {
    Impl& s = *impl_;
    if (s.simulated) {
        LOGI("[STORE] self-test: a Store read was asked for; the simulated answer stands");
        return;
    }
    if (s.worker.joinable()) {
        s.shared->Enqueue(Task::Refresh);
    }
}

std::vector<Event> StoreLicense::Take() {
    Impl& s = *impl_;
    std::vector<Event> taken;
    winrt::agile_ref<StoreProduct> agileProduct;
    bool hasProduct = false;
    {
        std::lock_guard<std::mutex> lock(s.shared->mutex);
        taken.swap(s.shared->events);
        if (s.shared->productReady) {
            s.shared->productReady = false;
            agileProduct = std::move(s.shared->product);
            s.shared->product = nullptr;
            hasProduct = true;
        }
    }
    if (hasProduct) {
        StoreProduct product{nullptr};
        try {
            product = agileProduct.get();
        } catch (const winrt::hresult_error& error) {
            LOGW("[STORE] could not resolve Store product on UI thread (0x%08lX: %ls)", Code(error), error.message().c_str());
        } catch (const std::exception& error) {
            LOGW("[STORE] could not resolve Store product on UI thread (%s)", error.what());
        }
        if (product) {
            s.StartPurchaseDialog(product);  // this is the window's thread
        } else {
            s.buying = false;
            Event failed;
            failed.type = Event::Type::Purchase;
            failed.outcome = Purchase::Failed;
            taken.push_back(failed);
        }
    }
    for (Event& event : taken) {
        if (event.type == Event::Type::Purchase) {
            event.plan = s.buyingPlan;
            s.buying = false;
        } else if (event.type == Event::Type::Rating) {
            s.rating = false;
        }
    }
    return taken;
}

void StoreLicense::Stop() {
    Impl& s = *impl_;
    s.shared->quitting.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(s.shared->mutex);
        s.shared->closed = true;
        s.shared->tasks.clear();
        s.shared->later.clear();
        s.shared->tasks.push_back(Task::Quit);
    }
    s.shared->wake.notify_all();
    // A purchase or rating dialog still open is cancelled, not waited for: its handler finds
    // the shared state closed and posts nothing.
    const auto cancel = [](const auto& operation, const char* what) {
        if (!operation) return;
        try {
            if (operation.Status() != AsyncStatus::Started) return;
            operation.Cancel();
            LOGI("[STORE] %s still open at close: cancelled", what);
        } catch (const winrt::hresult_error& error) {
            LOGW("[STORE] could not cancel the %s on close (0x%08lX)", what, Code(error));
        } catch (...) {
            LOGW("[STORE] could not cancel the %s on close", what);
        }
    };
    cancel(s.addOns, "plan lookup");
    cancel(s.lookup, "purchase");
    cancel(s.request, "purchase");
    cancel(s.rateRequest, "rating");
    s.addOns = nullptr;
    s.lookup = nullptr;
    s.request = nullptr;
    s.rateRequest = nullptr;
    // Abandoned, not released, for the reason given at the end of Impl::Loop.
    (void)winrt::detach_abi(s.purchaseContext);
    if (!s.worker.joinable()) {
        return;
    }
    // The reader thread leaves its loop within a poll of its wait. It is not waited for
    // without limit: a thread stuck inside the Store library must not keep a closed PhonePort
    // alive. A PhonePort that never exits holds the single-instance mutex, so the next start
    // hands over to a process with no window and nothing appears.
    bool done = false;
    {
        std::unique_lock<std::mutex> lock(s.shared->mutex);
        done = s.shared->done.wait_for(lock, kQuitTimeout, [&s] { return s.shared->readerDone; });
    }
    if (done) {
        s.worker.join();
    } else {
        LOGW("[STORE] the license thread did not stop in %lld s; closing without it",
             static_cast<long long>(kQuitTimeout.count()));
        s.worker.detach();
    }
}

}  // namespace store_license
