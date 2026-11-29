#pragma once

#include <app/AppModels.hpp>
#include <app/RatingPromptPolicy.hpp>
#include <app/AppPresentation.hpp>
#include <core/SettingsStore.hpp>
#include <condition_variable>
#include <mutex>
#include <app/DeviceFactPublicationFence.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

class StartupTaskCoordinator;

namespace apc::audio {
class AudioStreamWatchdog;
} // namespace apc::audio

namespace apc::device {
class DeviceService;
struct DeviceServiceSnapshot;
} // namespace apc::device

namespace apc::app {

// The controller is a transport- and UI-free application boundary.
class AppController final {
    struct EventState;

public:
    struct EventNotification {
        std::uint64_t Revision = 0;
        AppEvent Event;
        std::optional<DeviceFactPublicationFence::Token> DeviceToken;
    };
    using EventHandler = std::function<void(EventNotification const&)>;
    using SubscriptionId = std::uint64_t;

    class Subscription final {
    public:
        Subscription() noexcept = default;
        ~Subscription();

        Subscription(Subscription const&) = delete;
        Subscription& operator=(Subscription const&) = delete;
        Subscription(Subscription&& other) noexcept;
        Subscription& operator=(Subscription&& other) noexcept;

        void Reset() noexcept;
        [[nodiscard]] explicit operator bool() const noexcept { return m_id != 0; }

    private:
        friend class AppController;

        Subscription(std::weak_ptr<EventState> state, SubscriptionId id) noexcept
            : m_state(std::move(state)), m_id(id) {}

        std::weak_ptr<EventState> m_state;
        SubscriptionId m_id = 0;
    };

    struct Observation {
        AppSnapshot Snapshot;
        std::uint64_t Revision = 0;
        Subscription Updates;
    };

    AppController(std::shared_ptr<SettingsStore> settings,
                  std::shared_ptr<apc::device::DeviceService> devices,
                  std::weak_ptr<AppPresentation> presentation = {},
                  std::shared_ptr<StartupTaskCoordinator> startupTask = {},
                  std::shared_ptr<apc::audio::AudioStreamWatchdog> audioStreams = {});
    enum class StartupConnectionStatus { Unavailable, NoTargets, Submitted };
    // Lifecycle action: submits targets from one settings snapshot to the device owner.
    // Submitted does not mean the asynchronous connections have succeeded.
    [[nodiscard]] StartupConnectionStatus RestoreStartupConnections() const;

    // Callback-safe: closes admission without waiting for admitted calls or observers.
    // Already admitted calls may finish; the lifecycle owner drains them with Shutdown.
    void RequestStop() noexcept;
    // Lifecycle join: call outside controller calls and owner/observer callbacks.
    // Keep the controller alive until every admitted caller has returned.
    void Shutdown() noexcept;
    ~AppController();

    AppController(AppController const&) = delete;
    AppController& operator=(AppController const&) = delete;
    AppController(AppController&&) = delete;
    AppController& operator=(AppController&&) = delete;

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Settings Actions //////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    enum class StartupTaskRequestResult { Accepted, Unavailable };
    StartupTaskRequestResult RefreshStartupTask() const noexcept;
    StartupTaskRequestResult SetStartWithWindows(bool enabled) const noexcept;

    SettingsMutationResult SetGlobalConnectOnStartup(bool enabled) const;
    SettingsMutationResult SetGlobalReconnectOnConnectionLoss(bool enabled) const;
    SettingsMutationResult SetAllowIncomingConnections(bool enabled) const;
    SettingsMutationResult SetShowNotifications(bool enabled) const;
    SettingsMutationResult SetSystemBackdropEffects(bool enabled) const;
    SettingsMutationResult SetPrivacyMode(bool enabled) const;
    SettingsMutationResult SetLanguage(std::wstring language) const;
    // Store rating prompt: records the first launch once and marks the one-shot
    // notification as shown after it was presented.
    void RecordAppStart() const noexcept;
    SettingsMutationResult MarkRatingPromptShown() const;
    SettingsMutationResult SetSettingsWindowBounds(PersistedWindowBounds bounds) const;
    SettingsMutationResult ClearSettingsWindowBounds() const;
    SettingsMutationResult SetDeviceConnectOnStartup(std::wstring const& id, bool enabled) const;
    SettingsMutationResult SetDeviceReconnectOnConnectionLoss(std::wstring const& id, bool enabled) const;
    SettingsMutationResult ForgetDevice(std::wstring const& id) const;

    [[nodiscard]] AppSnapshot Snapshot() const noexcept;
    // Snapshot capture and registration share an event-revision fence. A callback
    // can run before return; consumers serialize applying the initial value and
    // updates, retaining the largest Revision they have already applied.
    [[nodiscard]] Observation SnapshotAndSubscribe(EventHandler handler);

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// UI Actions ////////////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    [[nodiscard]] AppResult ShowDevicePicker(DevicePickerOpenMode mode,
                                             AppCommandContext const& context = {}) const noexcept;
    [[nodiscard]] AppResult ShowSettings(AppCommandContext const& context = {}) const noexcept;

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Device Actions ////////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    [[nodiscard]] AppResult Connect(DeviceSelector target, AppCommandContext const& context) const;
    [[nodiscard]] AppResult Disconnect(DeviceSelector target, AppCommandContext const& context) const;
    [[nodiscard]] AppResult ToggleDefault(AppCommandContext const& context) const;
    [[nodiscard]] AppResult Toggle(DeviceSelector target, AppCommandContext const& context) const;
    [[nodiscard]] AppResult DisconnectAll(AppCommandContext const& context) const noexcept;
    // Requests one restart of the capture path for the target, or for every connected device without a
    // target. Success means the request was admitted; the restart itself completes asynchronously.
    [[nodiscard]] AppResult RefreshAudio(std::optional<DeviceSelector> target,
                                         AppCommandContext const& context) const noexcept;

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Device Settings ///////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    [[nodiscard]] AppResult SetDefault(std::wstring_view deviceId) const;
    [[nodiscard]] AppResult ClearDefault(AppCommandContext const& context = {}) const;
    [[nodiscard]] AppResult SetAlias(std::wstring_view deviceId, std::wstring_view alias) const;
    [[nodiscard]] AppResult ClearAlias(std::wstring_view deviceId) const;
    [[nodiscard]] AppResult SetDefault(DeviceSelector target, AppCommandContext const& context) const;
    [[nodiscard]] AppResult
    SetAlias(DeviceSelector const& target, std::wstring_view alias, AppCommandContext const& context) const;
    [[nodiscard]] AppResult ClearAlias(DeviceSelector const& target, AppCommandContext const& context) const;

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Queries ///////////////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    [[nodiscard]] AppResult ListDevices(AppCommandContext const& context) const noexcept;
    [[nodiscard]] AppResult Status(AppCommandContext const& context) const noexcept;
    [[nodiscard]] AppResult ShowDefault(AppCommandContext const& context) const noexcept;
    [[nodiscard]] AppResult ListAliases(AppCommandContext const& context) const noexcept;

    // Publications have one total revision order. Reentrant and concurrent publications queue behind the current
    // delivery; callbacks never overlap. Reset drains an admitted callback, except when called by that callback.
    [[nodiscard]] Subscription Subscribe(EventHandler handler);
    void Publish(AppEvent const& event) const noexcept;
    [[nodiscard]] bool IsCurrent(EventNotification const& notification) const;

private:
    template <typename Action>
    [[nodiscard]] AppResult
    WithAdmission(AppCommandKind kind, AppCommandContext const& context, Action&& action) const noexcept;
    template <typename Action>
    [[nodiscard]] AppResult
    WithSettings(AppCommandKind kind, AppCommandContext const& context, Action&& action) const noexcept;
    [[nodiscard]] AppResult
    PresentationResult(AppCommandKind kind, AppUiActionResult const& action, SettingsData const& settings) const;
    [[nodiscard]] AppResult WriteAlias(AppCommandKind kind,
                                       DeviceSelector const& target,
                                       std::wstring_view alias,
                                       AppCommandContext const& context) const;

    template <typename Mutation> SettingsMutationResult MutateSettings(Mutation&& mutation) const noexcept;
    bool RememberKnownDevice(std::wstring const& id) const;

    static constexpr auto c_refreshTimeout = std::chrono::milliseconds{2500};
    struct DeviceRecord {
        // External identities remain opaque even when they exceed the
        // persistence format's DeviceId bound.
        std::wstring Id;
        std::wstring Name;
        std::wstring Alias;
        DeviceConnectionState State = DeviceConnectionState::Idle;
        bool IsConnected = false;
        bool IsKnown = false;

        friend bool operator==(DeviceRecord const&, DeviceRecord const&) = default;
    };

    // Commands and snapshots acquire a lease before accessing their owners.
    // Shutdown closes admission and waits for these leases before host teardown.
    class CallLease final {
    public:
        explicit CallLease(AppController const& owner) noexcept;
        CallLease(CallLease const&) = delete;
        CallLease& operator=(CallLease const&) = delete;
        ~CallLease();

        [[nodiscard]] bool Acquired() const noexcept { return m_acquired; }

    private:
        AppController const& m_owner;
        bool m_acquired = false;
    };

    struct Resolution {
        AppResultCode Code = AppResultCode::Success;
        AppOutcomeReason Reason = AppOutcomeReason::None;
        std::wstring RequestedTarget;
        std::optional<DeviceRecord> Device;
        AppTargetSnapshot Target;
        bool HasTarget = false;
    };

    [[nodiscard]] AppResult RunDeviceOperation(AppCommandKind kind,
                                               DeviceSelector const& target,
                                               AppCommandContext const& context,
                                               std::vector<DeviceRecord> const& devices,
                                               SettingsData const& settings) const;
    [[nodiscard]] AppResult
    RunConnectionAction(AppCommandKind kind, DeviceSelector target, AppCommandContext const& context) const;
    [[nodiscard]] Resolution Resolve(DeviceSelector const& selector,
                                     std::vector<DeviceRecord> const& devices,
                                     SettingsData const& settings) const;

    [[nodiscard]] std::vector<DeviceRecord>
    BuildDevices(bool refresh, AppCommandContext const& context, SettingsData const& settings) const;
    [[nodiscard]] std::vector<DeviceRecord> BuildDevicesWithoutRefresh(SettingsData const& settings) const;
    [[nodiscard]] std::optional<SettingsSnapshot> ReadSettings() const noexcept;
    // Concurrent readers may complete out of order. Retry outside the mutex
    // when another reader has already observed a newer Store revision.
    [[nodiscard]] std::optional<SettingsSnapshot> ReadCoherentSettings() const noexcept;
    [[nodiscard]] static std::vector<DeviceRecord> SessionRecords(apc::device::DeviceServiceSnapshot const& snapshot);
    [[nodiscard]] AppSnapshot CaptureSnapshot() const;
    void RefreshDevices(AppCommandContext const& context) const;
    [[nodiscard]] std::vector<DeviceRecord> MergeDevices(std::vector<DeviceRecord> refreshed,
                                                         std::vector<DeviceRecord> const& connected,
                                                         SettingsData const& settings) const;
    [[nodiscard]] AppSnapshot BuildSnapshot(std::vector<DeviceRecord> devices,
                                            SettingsData const& settings,
                                            std::uint64_t generation,
                                            std::uint64_t pickerGeneration,
                                            bool isRunning) const;

    [[nodiscard]] AppResult DeviceQueryResult(AppSnapshot snapshot) const;
    [[nodiscard]] AppResult MakeFailure(AppCommandKind command,
                                        AppResultCode code,
                                        AppOutcomeReason reason,
                                        std::wstring requestedTarget = {}) const;
    [[nodiscard]] AppResult MakeFailure(AppCommandKind command,
                                        AppResultCode code,
                                        AppOutcomeReason reason,
                                        SettingsData const& settings,
                                        std::wstring requestedTarget = {}) const;
    [[nodiscard]] AppResult MakeTargetResult(AppCommandKind command,
                                             Resolution const& resolution,
                                             SettingsData const& settings,
                                             AppResultCode code,
                                             AppOutcomeReason reason) const;
    [[nodiscard]] std::optional<DeviceSnapshot> ToSnapshot(DeviceRecord const& record) const;
    [[nodiscard]] std::optional<DeviceSnapshot> PostOperationDevice(std::wstring_view deviceId,
                                                                    std::vector<DeviceRecord> const& devices) const;

    [[nodiscard]] static std::optional<DeviceRecord> FindById(std::vector<DeviceRecord> const& devices,
                                                              std::wstring_view id);
    [[nodiscard]] static AppResultCode ToResultCode(AppActionStatus status) noexcept;
    [[nodiscard]] static AppOutcomeReason OperationReason(AppCommandKind command) noexcept;
    // A refresh may use a shorter private deadline and fall back to current
    // inputs. Mutations recheck the caller's context after resolution so a
    // cancelled command cannot act on that fallback.
    [[nodiscard]] static std::optional<AppResultCode>
    MutationAdmissionFailure(AppCommandContext const& context) noexcept;
    [[nodiscard]] static bool IsRefreshNeeded(DeviceSelectorKind selectorKind) noexcept;
    [[nodiscard]] static AppCommandContext CappedRefreshContext(AppCommandContext const& context);
    static void AdvanceGeneration(std::uint64_t& generation) noexcept;
    void ApplySessionStates(std::vector<DeviceRecord>& devices,
                            std::vector<DeviceRecord> const& connectedDevices) const;

    [[nodiscard]] AppActionStatus PerformDeviceOperation(std::wstring_view id, AppCommandContext const& context) const;
    std::shared_ptr<SettingsStore> m_settings;
    std::weak_ptr<AppPresentation> m_presentation;
    mutable std::mutex m_stateMutex;
    mutable std::condition_variable m_noActiveCalls;
    mutable std::optional<std::uint64_t> m_lastSettingsRevision;
    mutable std::optional<std::uint64_t> m_lastDeviceGeneration;
    mutable std::optional<std::uint64_t> m_lastStartupPublication;
    mutable std::uint64_t m_generation = 0;
    mutable std::uint64_t m_pickerGeneration = 0;
    mutable std::size_t m_activeCalls = 0;
    bool m_running = true;
    std::shared_ptr<EventState> m_eventState;
    std::shared_ptr<apc::device::DeviceService> m_devices;
    std::shared_ptr<apc::audio::AudioStreamWatchdog> m_audioStreams;
    std::uint64_t m_deviceSubscription = 0;
    SettingsStore::Subscription m_settingsSubscription;
    std::shared_ptr<StartupTaskCoordinator> m_startupTask;
    std::uint64_t m_startupSubscription = 0;
};

} // namespace apc::app
