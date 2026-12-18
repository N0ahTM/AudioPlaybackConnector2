#include <pch.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <winrt/Windows.Media.Audio.h>

#include <core/DeviceWatcher.hpp>

#include <stdexcept>
#include <utility>

namespace apc::device {
namespace {

device_picker::DeviceInventorySnapshot BuildSnapshot(std::uint64_t inventoryGeneration,
                                                     bool enumerationComplete,
                                                     std::unordered_map<std::wstring, std::wstring> const& devices) {
    device_picker::DeviceInventorySnapshot snapshot;
    snapshot.Generation = inventoryGeneration;
    snapshot.EnumerationComplete = enumerationComplete;
    snapshot.Devices.reserve(devices.size());
    for (auto const& [id, name] : devices) {
        snapshot.Devices.push_back({id, name});
    }
    std::ranges::sort(snapshot.Devices, [](auto const& left, auto const& right) {
        auto const leftName = left.Name.empty() ? std::wstring_view(left.Id) : std::wstring_view(left.Name);
        auto const rightName = right.Name.empty() ? std::wstring_view(right.Id) : std::wstring_view(right.Name);
        if (leftName != rightName) return leftName < rightName;
        return left.Id < right.Id;
    });
    return snapshot;
}

class WindowsDeviceInformationWatcher final : public DeviceWatcherRegistration {
public:
    explicit WindowsDeviceInformationWatcher(DeviceWatcherCallbacks callbacks, util::LogSink log)
        : m_log(std::move(log)) {
        auto const selector = winrt::Windows::Media::Audio::AudioPlaybackConnection::GetDeviceSelector();
        m_watcher = winrt::Windows::Devices::Enumeration::DeviceInformation::CreateWatcher(selector);

        m_addedToken = m_watcher.Added([deviceAdded = std::move(callbacks.DeviceAdded)](auto const&, auto const& args) {
            if (deviceAdded) deviceAdded({std::wstring(args.Id()), std::wstring(args.Name())});
        });
        m_removedToken =
            m_watcher.Removed([deviceRemoved = std::move(callbacks.DeviceRemoved)](auto const&, auto const& args) {
                if (deviceRemoved) deviceRemoved(std::wstring(args.Id()));
            });
        m_enumerationCompletedToken = m_watcher.EnumerationCompleted(
            [enumerationCompleted = std::move(callbacks.EnumerationCompleted)](auto const&, auto const&) {
                if (enumerationCompleted) enumerationCompleted();
            });
    }

    ~WindowsDeviceInformationWatcher() override {
        Stop();
        RevokeCallbacks();
    }

    void Start() override { m_watcher.Start(); }

    void Stop() noexcept override {
        if (!m_watcher) return;
        try {
            // The owner stops the watcher before releasing it and the destructor stops it again; Windows rejects a
            // second Stop with E_ILLEGAL_METHOD_CALL, so only a running watcher is stopped.
            using winrt::Windows::Devices::Enumeration::DeviceWatcherStatus;
            auto const status = m_watcher.Status();
            if (status != DeviceWatcherStatus::Started && status != DeviceWatcherStatus::EnumerationCompleted) return;
            m_watcher.Stop();
        } catch (winrt::hresult_error const& error) {
            m_log.Exception(L"[DeviceWatcher] failed to stop DeviceInformation watcher", error);
        } catch (std::exception const& error) {
            m_log.Exception(L"[DeviceWatcher] failed to stop DeviceInformation watcher", error);
        } catch (...) {
            m_log.UnknownException(L"[DeviceWatcher] failed to stop DeviceInformation watcher");
        }
    }

    void RevokeCallbacks() noexcept override {
        if (!m_watcher) return;
        Revoke(m_addedToken, [this](winrt::event_token token) { m_watcher.Added(token); });
        Revoke(m_removedToken, [this](winrt::event_token token) { m_watcher.Removed(token); });
        Revoke(m_enumerationCompletedToken,
               [this](winrt::event_token token) { m_watcher.EnumerationCompleted(token); });
    }

private:
    template <typename Revoker> void Revoke(winrt::event_token& token, Revoker&& revoke) noexcept {
        if (token.value == 0) return;
        auto const tokenToRevoke = std::exchange(token, {});
        try {
            std::forward<Revoker>(revoke)(tokenToRevoke);
        } catch (winrt::hresult_error const& error) {
            m_log.Exception(L"[DeviceWatcher] failed to revoke DeviceInformation watcher callback", error);
        } catch (std::exception const& error) {
            m_log.Exception(L"[DeviceWatcher] failed to revoke DeviceInformation watcher callback", error);
        } catch (...) {
            m_log.UnknownException(L"[DeviceWatcher] failed to revoke DeviceInformation watcher callback");
        }
    }

    util::LogSink m_log;
    winrt::Windows::Devices::Enumeration::DeviceWatcher m_watcher{nullptr};
    winrt::event_token m_addedToken{};
    winrt::event_token m_removedToken{};
    winrt::event_token m_enumerationCompletedToken{};
};

class WindowsDeviceWatcherPlatform final : public DeviceWatcherPlatform {
    util::LogSink m_log;

public:
    explicit WindowsDeviceWatcherPlatform(util::LogSink log) : m_log(std::move(log)) {}
    [[nodiscard]] std::unique_ptr<DeviceWatcherRegistration>
    CreateDeviceInformationWatcher(DeviceWatcherCallbacks callbacks) override {
        return std::make_unique<WindowsDeviceInformationWatcher>(std::move(callbacks), m_log);
    }

    winrt::Windows::Foundation::IAsyncAction RefreshAsync(RefreshCompletion completion) override {
        auto const selector = winrt::Windows::Media::Audio::AudioPlaybackConnection::GetDeviceSelector();
        auto devices = co_await winrt::Windows::Devices::Enumeration::DeviceInformation::FindAllAsync(selector);

        std::vector<device_picker::DeviceIdentity> inventory;
        inventory.reserve(static_cast<std::size_t>(devices.Size()));
        for (auto const& device : devices) {
            inventory.push_back({std::wstring(device.Id()), std::wstring(device.Name())});
        }
        if (completion) completion(devices, std::move(inventory));
        co_return;
    }
};

} // namespace

struct DeviceWatcher::State : std::enable_shared_from_this<DeviceWatcher::State> {
    util::LogSink Log;
    SerializedExecutor Executor;
    FactSink PublishFact;
    std::unique_ptr<DeviceWatcherPlatform> Platform;
    std::unique_ptr<DeviceWatcherRegistration> Registration;
    std::unordered_map<std::wstring, std::wstring> Devices;
    std::atomic_uint64_t WatcherGeneration = 0;
    std::atomic_uint64_t InventoryVersion = 0;
    std::uint64_t InventoryGeneration = 0;
    std::atomic_bool IsWatcherRunning = false;
    bool IsEnumerationComplete = false;
    std::atomic_bool IsShutdown = false;

    [[nodiscard]] device_picker::DeviceInventorySnapshot Snapshot() const {
        return BuildSnapshot(InventoryGeneration, IsEnumerationComplete, Devices);
    }

    void Publish(DeviceWatcherFactKind kind, std::wstring deviceId = {}, std::wstring deviceName = {}) {
        if (!PublishFact) return;
        DeviceWatcherFact fact;
        fact.Kind = kind;
        fact.WatcherGeneration = WatcherGeneration.load(std::memory_order_acquire);
        fact.Inventory = Snapshot();
        fact.DeviceId = std::move(deviceId);
        fact.DeviceName = std::move(deviceName);
        PublishFact(fact);
    }

    void PostDeviceAdded(std::uint64_t callbackGeneration, device_picker::DeviceIdentity device) {
        auto weak = weak_from_this();
        Executor([weak, callbackGeneration, device = std::move(device)]() mutable {
            if (auto state = weak.lock()) state->OnDeviceAdded(callbackGeneration, std::move(device));
        });
    }

    void PostDeviceRemoved(std::uint64_t callbackGeneration, std::wstring deviceId) {
        auto weak = weak_from_this();
        Executor([weak, callbackGeneration, deviceId = std::move(deviceId)]() mutable {
            if (auto state = weak.lock()) state->OnDeviceRemoved(callbackGeneration, std::move(deviceId));
        });
    }

    void PostEnumerationCompleted(std::uint64_t callbackGeneration) {
        auto weak = weak_from_this();
        Executor([weak, callbackGeneration] {
            if (auto state = weak.lock()) state->OnEnumerationCompleted(callbackGeneration);
        });
    }

    void OnDeviceAdded(std::uint64_t callbackGeneration, device_picker::DeviceIdentity device) {
        if (!Accepts(callbackGeneration)) return;
        ++InventoryVersion;
        auto [entry, inserted] = Devices.try_emplace(device.Id, device.Name);
        bool const inventoryChanged = inserted || entry->second != device.Name;
        if (inventoryChanged) {
            entry->second = device.Name;
            ++InventoryGeneration;
        }
        Publish(DeviceWatcherFactKind::DeviceAdded, std::move(device.Id), std::move(device.Name));
        if (inventoryChanged) Publish(DeviceWatcherFactKind::InventoryChanged);
    }

    void OnDeviceRemoved(std::uint64_t callbackGeneration, std::wstring deviceId) {
        if (!Accepts(callbackGeneration)) return;
        ++InventoryVersion;
        bool const inventoryChanged = Devices.erase(deviceId) != 0;
        if (inventoryChanged) ++InventoryGeneration;
        Publish(DeviceWatcherFactKind::DeviceRemoved, std::move(deviceId));
        if (inventoryChanged) Publish(DeviceWatcherFactKind::InventoryChanged);
    }

    void OnEnumerationCompleted(std::uint64_t callbackGeneration) {
        if (!Accepts(callbackGeneration) || IsEnumerationComplete) return;
        IsEnumerationComplete = true;
        ++InventoryVersion;
        ++InventoryGeneration;
        Publish(DeviceWatcherFactKind::EnumerationCompleted);
        Publish(DeviceWatcherFactKind::InventoryChanged);
    }

    [[nodiscard]] bool Accepts(std::uint64_t callbackGeneration) const noexcept {
        return !IsShutdown.load(std::memory_order_acquire) && IsWatcherRunning.load(std::memory_order_acquire) &&
               callbackGeneration == WatcherGeneration.load(std::memory_order_acquire);
    }

    void StopRegistration() noexcept {
        auto registration = std::move(Registration);
        if (!registration) return;
        registration->Stop();
        registration->RevokeCallbacks();
    }
};

DeviceWatcher::DeviceWatcher(SerializedExecutor serializedExecutor,
                             FactSink factSink,
                             std::unique_ptr<DeviceWatcherPlatform> platform,
                             util::LogSink log)
    : m_state(std::make_shared<State>()) {
    if (!serializedExecutor) throw std::invalid_argument("DeviceWatcher requires a serialized executor");
    m_state->Log = log;
    m_state->Executor = std::move(serializedExecutor);
    m_state->PublishFact = std::move(factSink);
    m_state->Platform = platform ? std::move(platform) : std::make_unique<WindowsDeviceWatcherPlatform>(std::move(log));
}

DeviceWatcher::~DeviceWatcher() {
    Shutdown();
}

bool DeviceWatcher::Start() {
    auto const state = m_state;
    if (!state || state->IsShutdown.load(std::memory_order_acquire) ||
        state->IsWatcherRunning.load(std::memory_order_acquire)) {
        return false;
    }

    auto const watcherGeneration = ++state->WatcherGeneration;
    state->IsWatcherRunning = true;
    state->IsEnumerationComplete = false;
    state->Devices.clear();
    ++state->InventoryVersion;
    ++state->InventoryGeneration;

    DeviceWatcherCallbacks callbacks;
    auto weak = std::weak_ptr<State>(state);
    callbacks.DeviceAdded = [weak, watcherGeneration](device_picker::DeviceIdentity device) mutable {
        if (auto callbackState = weak.lock()) callbackState->PostDeviceAdded(watcherGeneration, std::move(device));
    };
    callbacks.DeviceRemoved = [weak, watcherGeneration](std::wstring deviceId) mutable {
        if (auto callbackState = weak.lock()) callbackState->PostDeviceRemoved(watcherGeneration, std::move(deviceId));
    };
    callbacks.EnumerationCompleted = [weak, watcherGeneration] {
        if (auto callbackState = weak.lock()) callbackState->PostEnumerationCompleted(watcherGeneration);
    };

    std::unique_ptr<DeviceWatcherRegistration> registration;
    try {
        registration = state->Platform->CreateDeviceInformationWatcher(std::move(callbacks));
        if (!registration) throw std::runtime_error("DeviceWatcher platform returned no registration");
        registration->Start();
        if (!state->Accepts(watcherGeneration)) {
            registration->Stop();
            registration->RevokeCallbacks();
            return false;
        }
        state->Registration = std::move(registration);
        try {
            state->Publish(DeviceWatcherFactKind::InventoryChanged);
        } catch (...) {
            // Return ownership so the shared failure tail stops and revokes the
            // started registration instead of inspecting a moved-from pointer.
            registration = std::move(state->Registration);
            throw;
        }
        return true;
    } catch (winrt::hresult_error const& error) {
        state->Log.Exception(L"[DeviceWatcher] failed to create or start DeviceInformation watcher", error);
    } catch (std::exception const& error) {
        state->Log.Exception(L"[DeviceWatcher] failed to create or start DeviceInformation watcher", error);
    } catch (...) {
        state->Log.UnknownException(L"[DeviceWatcher] failed to create or start DeviceInformation watcher");
    }

    if (state->WatcherGeneration.load(std::memory_order_acquire) == watcherGeneration) {
        state->IsWatcherRunning = false;
        state->IsEnumerationComplete = false;
        ++state->WatcherGeneration;
    }
    if (registration) {
        registration->Stop();
        registration->RevokeCallbacks();
    }
    state->Publish(DeviceWatcherFactKind::InventoryChanged);
    return false;
}

void DeviceWatcher::Stop() noexcept {
    auto const state = m_state;
    if (!state || !state->IsWatcherRunning.load(std::memory_order_acquire)) return;

    state->IsWatcherRunning = false;
    state->IsEnumerationComplete = false;
    ++state->WatcherGeneration;
    ++state->InventoryGeneration;
    state->StopRegistration();
}

void DeviceWatcher::Shutdown() noexcept {
    auto const state = std::exchange(m_state, {});
    if (!state || state->IsShutdown.load(std::memory_order_acquire)) return;

    state->IsShutdown = true;
    state->IsWatcherRunning = false;
    state->IsEnumerationComplete = false;
    ++state->WatcherGeneration;
    state->StopRegistration();
}

winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Devices::Enumeration::DeviceInformationCollection>
DeviceWatcher::RefreshAsync() {
    auto const state = m_state;
    if (!state || state->IsShutdown.load(std::memory_order_acquire)) co_return nullptr;

    const auto watcherGeneration = state->WatcherGeneration.load(std::memory_order_acquire);
    const auto inventoryVersion = state->InventoryVersion.load(std::memory_order_acquire);
    struct RefreshResult {
        winrt::Windows::Devices::Enumeration::DeviceInformationCollection Devices{nullptr};
        std::vector<device_picker::DeviceIdentity> Inventory;
    };
    auto refreshResult = std::make_shared<RefreshResult>();
    co_await state->Platform->RefreshAsync(
        [refreshResult](auto refreshedDevices, std::vector<device_picker::DeviceIdentity> refreshedInventory) {
            refreshResult->Devices = std::move(refreshedDevices);
            refreshResult->Inventory = std::move(refreshedInventory);
        });

    std::unordered_map<std::wstring, std::wstring> refreshed;
    refreshed.reserve(refreshResult->Inventory.size());
    for (auto const& device : refreshResult->Inventory) {
        refreshed.insert_or_assign(device.Id, device.Name);
    }

    state->Executor([state, watcherGeneration, inventoryVersion, refreshed = std::move(refreshed)]() mutable {
        if (state->IsShutdown.load(std::memory_order_acquire) ||
            watcherGeneration != state->WatcherGeneration.load(std::memory_order_acquire) ||
            inventoryVersion != state->InventoryVersion.load(std::memory_order_acquire)) {
            return;
        }
        const bool changed = state->Devices != refreshed || !state->IsEnumerationComplete;
        if (!changed) return;
        state->Devices = std::move(refreshed);
        state->IsEnumerationComplete = true;
        ++state->InventoryVersion;
        ++state->InventoryGeneration;
        state->Publish(DeviceWatcherFactKind::InventoryChanged);
    });

    co_return refreshResult->Devices;
}

device_picker::DeviceInventorySnapshot DeviceWatcher::Snapshot() const {
    if (!m_state) return {};
    return m_state->Snapshot();
}

bool DeviceWatcher::IsRunning() const noexcept {
    return m_state && m_state->IsWatcherRunning.load(std::memory_order_acquire);
}

std::uint64_t DeviceWatcher::Generation() const noexcept {
    return m_state ? m_state->WatcherGeneration.load(std::memory_order_acquire) : 0;
}

} // namespace apc::device
