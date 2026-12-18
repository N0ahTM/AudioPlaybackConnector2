#include <pch.h>
#include <winrt/Windows.System.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <services/TrayController.hpp>
#include <core/TrayTooltipBuilder.hpp>
#include <algorithm>
#include <climits>
#include <format>
#include <utility>
#include <core/StringResources.hpp>
#include <core/ThemeHelper.hpp>
#include <ui/FlyoutPresenterStyle.hpp>
#include <util/Util.hpp>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Constructors / Destructor /////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

TrayController::TrayController(util::LogSink log, std::shared_ptr<StringResources const> strings)
    : m_log(std::move(log)), m_strings(std::move(strings)) {}

TrayController::~TrayController() {
    Teardown();
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Lifecycle /////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TrayController::Initialize(HWND hwnd,
                                winrt::Microsoft::UI::Xaml::Window mainWindow,
                                std::weak_ptr<apc::app::AppController> controller,
                                ExitCallback exit,
                                ShowHelpCallback showHelp) {
    m_appController = std::move(controller);
    m_exitCallback = std::move(exit);
    m_showHelpCallback = std::move(showHelp);
    m_isTearingDown.store(false);
    m_hwnd = hwnd;
    m_mainWindow = std::move(mainWindow);
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_lastLeftClickTick = 0;
    m_lastRightClickTick = 0;
    m_lastLeftDoubleClickTick = 0;
    m_lastPickerClosedOverTrayIconTick = 0;
    m_suppressNextTraySelectAfterPickerClosedOverTrayIcon = false;
    m_releaseDevicePickerPending = false;
    m_pickerRefreshPending = false;

    m_theme = GetSystemTheme();
    m_trayIcon = std::make_unique<TrayIcon>(m_log);
    m_trayIcon->Initialize(m_hwnd, m_trayCallbackMsg);
    m_log.Trace(L"[TrayController] TrayIcon initialized");

    auto weak = weak_from_this();

    auto root = m_mainWindow.Content().as<Controls::Grid>();
    if (root && root.XamlRoot()) {
        m_contextMenu = std::make_unique<TrayContextMenu>(m_log, m_strings, m_useSystemBackdropEffects);
        m_contextMenu->Initialize(
            root,
            [weak]() {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load())
                    self->ShowSettingsAfterPickerClosed();
            },
            [weak]() {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load() && self->m_showHelpCallback)
                    self->m_showHelpCallback();
            },
            [weak]() {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load()) self->LaunchBluetoothSettings();
            },
            [weak]() {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load() && self->m_exitCallback)
                    self->m_exitCallback();
            },
            [weak]() {
                auto self = weak.lock();
                if (!self || self->m_isTearingDown.load()) return;
                if (self->m_hwnd && IsWindow(self->m_hwnd)) {
                    SetWindowPos(self->m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            });
        m_log.Trace(L"[TrayController] TrayContextMenu initialized");
    }
    if (auto owner = m_appController.lock())
        SetSystemBackdropEffectsEnabled(owner->Snapshot().Settings.UseSystemBackdropEffects);
}

// Called directly by the host's window procedure on the owning UI thread.
void TrayController::OnSettingChange(LPARAM setting) {
    if (m_isTearingDown.load() || !m_trayIcon || !setting) return;
    if (CompareStringOrdinal(reinterpret_cast<LPCWCH>(setting), -1, L"ImmersiveColorSet", -1, TRUE) != CSTR_EQUAL)
        return;
    const auto theme = GetSystemTheme();
    if (theme == m_theme) return;
    m_theme = theme;
    m_trayIcon->UpdateTheme();
}

void TrayController::ApplyLanguage() {
    if (m_contextMenu) m_contextMenu->ApplyLanguage();
    if (m_devicePickerView) {
        auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        impl->ApplyLanguage();
    }
}

void TrayController::SetSystemBackdropEffectsEnabled(bool enabled) noexcept try {
    m_useSystemBackdropEffects->store(enabled, std::memory_order_relaxed);
    if (m_pickerFlyout) {
        if (enabled) {
            m_pickerFlyout.SystemBackdrop(winrt::Microsoft::UI::Xaml::Media::DesktopAcrylicBackdrop());
        } else {
            m_pickerFlyout.SystemBackdrop(nullptr);
        }
        if (m_pickerFlyout.Content()) {
            apc::ui::ApplyFlyoutPresenterStyle(
                m_pickerFlyout.Content().as<winrt::Microsoft::UI::Xaml::DependencyObject>(), enabled, m_log);
        }
    }
} catch (...) {
    m_log.UnknownException(L"[TrayController] ERROR: failed to apply backdrop setting");
}

void TrayController::Teardown() noexcept try {
    {
        std::scoped_lock lock(m_pickerOpenedMutex);
        m_isTearingDown.store(true);
    }
    m_pickerOpenedChanged.notify_all();

    // Marshal to UI thread if necessary so XAML objects are destroyed on the correct thread.
    if (m_mainWindow) {
        try {
            if (auto dispatcher = m_mainWindow.DispatcherQueue()) {
                if (!dispatcher.HasThreadAccess()) {
                    bool enqueued = false;
                    if (auto self = weak_from_this().lock()) {
                        enqueued = dispatcher.TryEnqueue([self = std::move(self)]() noexcept { self->Teardown(); });
                    }
                    if (enqueued) return;

                    m_log.Trace(
                        L"[TrayController] UI dispatcher unavailable during teardown; continuing best-effort cleanup");
                }
            }
        } catch (winrt::hresult_error const& ex) {
            m_log.Exception(L"[TrayController] ERROR: failed to marshal teardown to UI thread", ex);
        } catch (std::exception const& ex) {
            m_log.Exception(L"[TrayController] ERROR: failed to marshal teardown to UI thread", ex);
        } catch (...) {
            m_log.UnknownException(L"[TrayController] ERROR: failed to marshal teardown to UI thread");
        }
    }

    // These UI timers must stop before the flyout can dispatch reentrant window messages.
    if (m_hwnd) {
        KillTimer(m_hwnd, c_timerAnimation);
        KillTimer(m_hwnd, c_timerTransientTrayError);
    }
    m_connectingAnimationTimerActive = false;
    m_trayErrorUntil = {};
    m_transientTrayErrorTooltip.clear();

    if (m_pickerFlyout) {
        try {
            m_pickerFlyout.Hide();
        } catch (...) {
            m_log.Trace(L"[TrayController] ERROR: failed to hide picker flyout during teardown");
        }
    }
    if (m_devicePickerView) {
        try {
            auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
            impl->PrepareForRelease();
        } catch (winrt::hresult_error const& ex) {
            m_log.Exception(L"[TrayController] ERROR: failed to prepare picker for teardown", ex);
        } catch (std::exception const& ex) {
            m_log.Exception(L"[TrayController] ERROR: failed to prepare picker for teardown", ex);
        } catch (...) {
            m_log.UnknownException(L"[TrayController] ERROR: failed to prepare picker for teardown");
        }
    }
    m_showHelpCallback = nullptr;
    m_openSettingsAfterPickerClosed = false;
    m_appController.reset();
    m_exitCallback = nullptr;
    m_resourceStateChangedCallback = nullptr;
    if (m_trayIcon) {
        m_trayIcon->Remove();
        m_trayIcon.reset();
    }
    m_contextMenu.reset();
    m_devicePickerView = nullptr;
    m_pickerFlyout = nullptr;
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_hwnd = nullptr;
    m_devicePickerPreloadInitialized = false;
    m_releaseDevicePickerPending = false;
    m_pickerRefreshPending = false;
    m_lastLeftClickTick = 0;
    m_lastRightClickTick = 0;
    m_lastLeftDoubleClickTick = 0;
    m_lastPickerClosedOverTrayIconTick = 0;
    m_suppressNextTraySelectAfterPickerClosedOverTrayIcon = false;
} catch (winrt::hresult_error const& ex) {
    m_log.Exception(L"[TrayController] ERROR: unexpected teardown failure", ex);
} catch (std::exception const& ex) {
    m_log.Exception(L"[TrayController] ERROR: unexpected teardown failure", ex);
} catch (...) {
    m_log.UnknownException(L"[TrayController] ERROR: unexpected teardown failure");
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Callbacks /////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TrayController::SetResourceStateChangedCallback(ResourceStateChangedCallback callback) {
    m_resourceStateChangedCallback = std::move(callback);
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Actions ///////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TrayController::ShowTrayMenu() {
    if (m_isTearingDown.load()) return;
    m_log.Trace(L"[TrayController] OnTrayIconRightClick()");
    if (!m_contextMenu) {
        m_log.Trace(L"[TrayController] ERROR: m_contextMenu is null");
        return;
    }

    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(m_hwnd, &pt);

    auto dpi = GetDpiForWindow(m_hwnd);
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;

    SetForegroundWindow(m_hwnd);

    winrt::Windows::Foundation::Point point(
        static_cast<float>(pt.x) * USER_DEFAULT_SCREEN_DPI / static_cast<float>(dpi),
        static_cast<float>(pt.y) * USER_DEFAULT_SCREEN_DPI / static_cast<float>(dpi));

    m_log.Trace(L"[TrayController] ContextMenu showing at ({0}, {1}) with DPI={2}", point.X, point.Y, dpi);

    SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    auto resetTopmost = wil::scope_exit([this]() noexcept {
        if (m_hwnd && IsWindow(m_hwnd)) {
            SetWindowPos(m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    });
    try {
        if (m_contextMenu->ShowAt(point)) {
            resetTopmost.release();
        } else {
            m_log.Write(L"[TrayController] warning: context menu was not shown");
        }
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to show context menu", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to show context menu", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to show context menu");
    }
}

bool TrayController::ShowDevicePicker(bool toggleIfOpen) noexcept try {
    if (m_isTearingDown.load()) return false;
    m_log.Trace(L"[TrayController] OnTrayIconLeftClick()");

    auto const flyoutState = m_pickerFlyoutState.load();
    if (flyoutState == PickerFlyoutState::Open && m_pickerFlyout) {
        NotifyResourceStateChanged(true);
        if (toggleIfOpen) TryHideDevicePicker();
        return true;
    }

    if (flyoutState != PickerFlyoutState::Closed) {
        // Persisted in every build: a flyout that never reports Opened or Closed would leave the tray without a
        // picker, so it is abandoned once it has been stuck long enough, and the reason is visible in the log.
        auto const stateName = flyoutState == PickerFlyoutState::Opening   ? L"opening"
                               : flyoutState == PickerFlyoutState::Closing ? L"closing"
                                                                           : L"open without flyout";
        auto const since = flyoutState == PickerFlyoutState::Closing ? m_pickerClosingTick : m_pickerOpenRequestedTick;
        auto const elapsedMs = GetTickCount64() - since;
        if (flyoutState != PickerFlyoutState::Open && elapsedMs < c_pickerStuckRecoveryMs) {
            m_log.Write(std::format(
                L"[TrayController] warning: picker request ignored, flyout state={} for {} ms", stateName, elapsedMs));
            return false;
        }
        m_log.Write(std::format(
            L"[TrayController] warning: picker flyout stuck, state={} for {} ms; recreating it", stateName, elapsedMs));
        AbandonStuckDevicePicker();
    }

    if (m_suppressNextTraySelectAfterPickerClosedOverTrayIcon) {
        constexpr ULONGLONG c_trayLightDismissSuppressMs = 2000;
        auto const elapsedSinceDismiss = GetTickCount64() - m_lastPickerClosedOverTrayIconTick;
        m_suppressNextTraySelectAfterPickerClosedOverTrayIcon = false;
        if (elapsedSinceDismiss < c_trayLightDismissSuppressMs) {
            m_log.Trace(L"[TrayController] Picker flyout reopen suppressed after tray light-dismiss");
            if (toggleIfOpen) return false;
        }
    }

    auto rect = m_trayIcon->GetIconRect();
    if (!rect) {
        m_log.Trace(L"[TrayController] ERROR: GetIconRect() returned null");
        return false;
    }

    auto root = m_mainWindow.Content().as<Controls::Grid>();
    if (!root) {
        m_log.Trace(L"[TrayController] ERROR: MainWindow.Content() is not a Grid");
        return false;
    }

    if (!EnsureDevicePickerViewCreated()) {
        return false;
    }
    m_pickerRefreshPending = false;
    m_hidePickerAfterOpen = false;
    m_pickerOpenRequestedTick = GetTickCount64();
    m_pickerFlyoutState.store(PickerFlyoutState::Opening);
    try {
        m_pickerFlyout = CreatePickerFlyout();
    } catch (winrt::hresult_error const& ex) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.Exception(L"[TrayController] ERROR: failed to create picker flyout", ex);
        return false;
    } catch (std::exception const& ex) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.Exception(L"[TrayController] ERROR: failed to create picker flyout", ex);
        return false;
    } catch (...) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.UnknownException(L"[TrayController] ERROR: failed to create picker flyout");
        return false;
    }

    auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
    impl->SetPresentationActive(true);
    auto deactivatePresentation = wil::scope_exit([impl]() noexcept { impl->SetPresentationActive(false); });
    if (impl->LoadDevices()) m_devicePickerPreloadInitialized = true;
    NotifyResourceStateChanged(true);

    POINT pt{rect->left, rect->top};
    ScreenToClient(m_hwnd, &pt);
    auto dpi = GetDpiForWindow(m_hwnd);
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;

    winrt::Windows::Foundation::Point point(
        static_cast<float>(pt.x) * USER_DEFAULT_SCREEN_DPI / static_cast<float>(dpi),
        static_cast<float>(pt.y) * USER_DEFAULT_SCREEN_DPI / static_cast<float>(dpi));

    SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    auto resetTopmost = wil::scope_exit([this]() noexcept {
        if (m_hwnd && IsWindow(m_hwnd)) {
            SetWindowPos(m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    });
    SetForegroundWindow(m_hwnd);

    Controls::Primitives::FlyoutShowOptions options;
    options.Position(point);
    try {
        m_pickerFlyout.ShowAt(root, options);
        resetTopmost.release();
        deactivatePresentation.release();
        return true;
    } catch (winrt::hresult_error const& ex) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.Exception(L"[TrayController] ERROR: failed to show picker flyout", ex);
        return false;
    } catch (std::exception const& ex) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.Exception(L"[TrayController] ERROR: failed to show picker flyout", ex);
        return false;
    } catch (...) {
        m_pickerFlyoutState.store(PickerFlyoutState::Closed);
        m_pickerFlyout = nullptr;
        m_pickerRefreshPending = false;
        NotifyResourceStateChanged(false);
        m_log.UnknownException(L"[TrayController] ERROR: failed to show picker flyout");
        return false;
    }
} catch (winrt::hresult_error const& ex) {
    TryHideDevicePicker();
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_pickerFlyout = nullptr;
    m_pickerRefreshPending = false;
    NotifyResourceStateChanged(false);
    m_log.Exception(L"[TrayController] ERROR: unexpected device picker show failure", ex);
    return false;
} catch (std::exception const& ex) {
    TryHideDevicePicker();
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_pickerFlyout = nullptr;
    m_pickerRefreshPending = false;
    NotifyResourceStateChanged(false);
    m_log.Exception(L"[TrayController] ERROR: unexpected device picker show failure", ex);
    return false;
} catch (...) {
    TryHideDevicePicker();
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_pickerFlyout = nullptr;
    m_pickerRefreshPending = false;
    NotifyResourceStateChanged(false);
    m_log.UnknownException(L"[TrayController] ERROR: unexpected device picker show failure");
    return false;
}

bool TrayController::RefreshVisualState(bool forceErrorWhenIdle) {
    auto controller = m_appController.lock();
    if (m_isTearingDown.load() || !controller || !m_trayIcon || !m_hwnd || !IsWindow(m_hwnd)) return true;

    const auto now = std::chrono::steady_clock::now();
    if (forceErrorWhenIdle) {
        m_trayErrorUntil = now + std::chrono::milliseconds(c_transientTrayErrorMs);
    }
    auto const snapshot = controller->Snapshot();
    if (!snapshot.IsRunning) return false;
    auto const& presentation = snapshot.Tray;
    const bool hasBusyOperations = presentation.HasBusyOperations;
    const bool hasConnections = !presentation.ConnectedDevices.empty();
    if (hasConnections) {
        m_trayErrorUntil = {};
        m_transientTrayErrorTooltip.clear();
    }
    const bool showTransientError = !hasConnections && !hasBusyOperations && now < m_trayErrorUntil;
    // A stream that has not delivered audio yet, including its restarts, pulses like a connection attempt; silence
    // after every restart is a steady caution icon. A connected device that is not playing never reaches here: the
    // watchdog only waits for audio while the source streams.
    const auto audioDelivery = presentation.AudioDelivery;
    const bool audioAwaited = hasConnections && audioDelivery == apc::app::AudioDeliveryState::AwaitingAudio;
    const bool audioSilent = hasConnections && audioDelivery == apc::app::AudioDeliveryState::Silent;

    TrayIconState desiredState = TrayIconState::Idle;
    bool timersReady = true;
    if (hasBusyOperations || audioAwaited) {
        desiredState = TrayIconState::Connecting;
        if (!m_connectingAnimationTimerActive) {
            if (SetTimer(m_hwnd, c_timerAnimation, 75, nullptr)) {
                m_connectingAnimationTimerActive = true;
            } else {
                timersReady = false;
                m_log.Trace(L"[TrayController] Connecting animation timer unavailable: {0}", GetLastError());
            }
        }
        KillTimer(m_hwnd, c_timerTransientTrayError);
    } else if (hasConnections) {
        desiredState = audioSilent ? TrayIconState::Warning : TrayIconState::Connected;
        KillTimer(m_hwnd, c_timerAnimation);
        m_connectingAnimationTimerActive = false;
        KillTimer(m_hwnd, c_timerTransientTrayError);
    } else if (showTransientError) {
        desiredState = TrayIconState::Error;
        KillTimer(m_hwnd, c_timerAnimation);
        m_connectingAnimationTimerActive = false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_trayErrorUntil - now);
        const auto delay = static_cast<UINT>(std::clamp<std::int64_t>(remaining.count(), 1, UINT_MAX));
        if (!SetTimer(m_hwnd, c_timerTransientTrayError, delay, nullptr)) {
            timersReady = false;
            m_log.Trace(L"[TrayController] Transient tray error timer unavailable: {0}", GetLastError());
        }
    } else {
        KillTimer(m_hwnd, c_timerAnimation);
        m_connectingAnimationTimerActive = false;
        KillTimer(m_hwnd, c_timerTransientTrayError);
        m_trayErrorUntil = {};
    }

    if (showTransientError && !m_transientTrayErrorTooltip.empty()) {
        m_trayIcon->SetTooltip(m_transientTrayErrorTooltip);
    } else if (desiredState == TrayIconState::Warning) {
        m_trayIcon->SetTooltip(std::wstring(m_strings->Get("AppName")) + L"\n" +
                               std::wstring(m_strings->Get("ConnectedNoAudio")));
    } else {
        m_trayIcon->SetTooltip(
            apc::tray::BuildTooltip(m_strings->Get("AppName"), m_strings->Get("Privacy_RedactedDevice"), snapshot));
    }
    m_trayIcon->SetState(desiredState);
    auto const pickerUpdated = RefreshDevicePickerState();
    auto const shellUpdated = ApplyPendingTrayUpdates();
    if (!shellUpdated && m_connectingAnimationTimerActive) {
        KillTimer(m_hwnd, c_timerAnimation);
        m_connectingAnimationTimerActive = false;
    }
    return pickerUpdated && shellUpdated && timersReady;
}

void TrayController::SetConnectionError(apc::app::DeviceConnectionErrorEvent::Reason reason) {
    using Reason = apc::app::DeviceConnectionErrorEvent::Reason;
    auto const key = [&] {
        switch (reason) {
            case Reason::TimedOut: return "RequestTimedOut";
            case Reason::Denied: return "DeniedBySystem";
            case Reason::ReconnectExhausted: return "AutoReconnectFailed";
            case Reason::Unknown: return "UnknownError";
        }
        return "UnknownError";
    }();
    m_transientTrayErrorTooltip = std::wstring(m_strings->Get("AppName")) + L"\n" + std::wstring(m_strings->Get(key));
}

bool TrayController::OnVisualTimer(UINT_PTR timerId) noexcept {
    if (m_isTearingDown.load()) return false;
    if (timerId == c_timerAnimation) {
        if (AdvanceConnectingFrame()) return false;
        KillTimer(m_hwnd, c_timerAnimation);
        m_connectingAnimationTimerActive = false;
        return true;
    }
    if (timerId == c_timerTransientTrayError) {
        KillTimer(m_hwnd, c_timerTransientTrayError);
        return true;
    }
    return false;
}

bool TrayController::RefreshDevicePickerState() noexcept {
    if (m_isTearingDown.load()) {
        return true;
    }
    if (!m_devicePickerView) {
        return true;
    }
    auto flyoutState = m_pickerFlyoutState.load();
    if (flyoutState == PickerFlyoutState::Opening) {
        m_pickerRefreshPending = true;
        return true;
    }
    if (flyoutState != PickerFlyoutState::Open) {
        return true;
    }
    if (!m_pickerFlyout || !m_pickerFlyout.Content()) {
        return false;
    }
    try {
        auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        impl->RenderDeviceList();
        return true;
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to refresh picker device state", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to refresh picker device state", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to refresh picker device state");
    }
    return false;
}

bool TrayController::InvalidateDevicePickerInventory() noexcept {
    if (m_isTearingDown.load() || !m_devicePickerView) return true;
    try {
        auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        return impl->InvalidateDeviceInventory();
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to invalidate picker inventory", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to invalidate picker inventory", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to invalidate picker inventory");
    }
    return false;
}

void TrayController::OnTaskbarCreated() {
    if (!m_trayIcon) return;
    m_trayIcon->Reregister();
    // Explorer may have restarted while theme messages were lost; resync the cache.
    m_theme = GetSystemTheme();
    m_trayIcon->UpdateTheme();
}

bool TrayController::AdvanceConnectingFrame() noexcept {
    if (!m_trayIcon) return false;
    try {
        return m_trayIcon->AdvanceConnectingFrame();
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: connecting frame update failed");
        return false;
    }
}

bool TrayController::ApplyPendingTrayUpdates() noexcept {
    if (!m_trayIcon) return false;
    try {
        return m_trayIcon->ApplyPendingUpdates();
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: pending tray update failed", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: pending tray update failed", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: pending tray update failed");
    }
    return false;
}

util::SettingsWindowPlacement TrayController::GetSettingsWindowPlacement() const {
    std::optional<RECT> anchorRect;
    if (m_trayIcon) {
        anchorRect = m_trayIcon->GetIconRect();
    }
    return util::CalculateSettingsWindowPlacement(anchorRect);
}

void TrayController::HandleTrayMessage([[maybe_unused]] WPARAM wParam, LPARAM lParam) noexcept try {
    if (m_isTearingDown.load()) return;

    auto dispatcher = m_mainWindow ? m_mainWindow.DispatcherQueue() : nullptr;
    if (dispatcher && !dispatcher.HasThreadAccess()) {
        auto weak = weak_from_this();
        bool enqueued = dispatcher.TryEnqueue([weak, wParam, lParam]() noexcept {
            if (auto self = weak.lock()) {
                self->HandleTrayMessage(wParam, lParam);
            }
        });
        if (!enqueued) {
            m_log.Trace(L"[TrayController] ERROR: failed to marshal tray message to UI thread");
        }
        return;
    }

    auto loword = LOWORD(lParam);

    constexpr ULONGLONG c_clickDebounceMs = 200;
    constexpr ULONGLONG c_doubleClickSuppressMs = 450;

    auto shouldProcess = [](ULONGLONG& lastTick, ULONGLONG debounceMs) {
        auto now = GetTickCount64();
        if (now - lastTick < debounceMs) {
            return false;
        }
        lastTick = now;
        return true;
    };

    switch (loword) {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            if (GetTickCount64() - m_lastLeftDoubleClickTick < c_doubleClickSuppressMs) {
                break;
            }
            if (shouldProcess(m_lastLeftClickTick, c_clickDebounceMs)) {
                if (auto controller = m_appController.lock()) {
                    // The UI callback cannot wait for its own flyout Opened event.
                    (void)controller->ShowDevicePicker(apc::app::DevicePickerOpenMode::ToggleIfOpen,
                                                       apc::app::AppCommandContext::Detached());
                }
            }
            break;

        case WM_LBUTTONDBLCLK:
            m_lastLeftDoubleClickTick = GetTickCount64();
            if (m_pickerFlyout && m_pickerFlyoutState.load() != PickerFlyoutState::Closed) {
                TryHideDevicePicker();
            }
            if (!m_isTearingDown.load()) {
                m_log.Trace(L"[TrayController] double click toggles the default device");
                if (auto controller = m_appController.lock())
                    (void)controller->ToggleDefault(apc::app::AppCommandContext::Detached());
            }
            break;

        case WM_CONTEXTMENU:
            if (shouldProcess(m_lastRightClickTick, c_clickDebounceMs)) {
                ShowTrayMenu();
            }
            break;

        case WM_RBUTTONUP:
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MOUSEMOVE:
        case NIN_BALLOONSHOW:
        case NIN_BALLOONHIDE:
        case NIN_BALLOONTIMEOUT:
        case NIN_BALLOONUSERCLICK: break;

        default: m_log.Trace(L"[TrayController] Unhandled tray message: 0x{0:X}", loword); break;
    }
} catch (winrt::hresult_error const& ex) {
    m_log.Exception(L"[TrayController] ERROR: tray message handling failed", ex);
} catch (std::exception const& ex) {
    m_log.Exception(L"[TrayController] ERROR: tray message handling failed", ex);
} catch (...) {
    m_log.UnknownException(L"[TrayController] ERROR: tray message handling failed");
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Internal Helpers //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

bool TrayController::EnsureDevicePickerViewCreated() noexcept {
    if (m_devicePickerView) {
        return true;
    }

    try {
        auto root = m_mainWindow.Content().as<Controls::Grid>();
        if (!root) {
            m_log.Trace(L"[TrayController] ERROR: EnsureDevicePickerViewCreated failed, Content() is not a Grid");
            return false;
        }
        if (!root.XamlRoot()) {
            m_log.Trace(L"[TrayController] ERROR: EnsureDevicePickerViewCreated failed, XamlRoot() is null");
            return false;
        }

        auto pickerView = winrt::AudioPlaybackConnector2::DevicePickerView();
        auto impl = pickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        auto weak = weak_from_this();
        impl->Initialize(
            m_appController,
            [weak] {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load()) self->TryHideDevicePicker();
            },
            [weak] {
                if (auto self = weak.lock(); self && !self->m_isTearingDown.load())
                    self->ShowSettingsAfterPickerClosed();
            },
            m_log,
            m_strings);
        m_devicePickerView = std::move(pickerView);
        m_releaseDevicePickerPending = false;
        return true;
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to create device picker", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to create device picker", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to create device picker");
    }
    m_devicePickerView = nullptr;
    return false;
}

void TrayController::PreloadDevicePicker() noexcept {
    try {
        if (m_isTearingDown.load() || m_devicePickerPreloadInitialized) {
            return;
        }

        if (!EnsureDevicePickerViewCreated()) {
            return;
        }

        auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        if (impl->LoadDevices()) {
            m_devicePickerPreloadInitialized = true;
        }
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to preload device picker", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to preload device picker", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to preload device picker");
    }
}

bool TrayController::IsDevicePickerLoaded() const noexcept {
    return m_devicePickerView != nullptr;
}

bool TrayController::IsDevicePickerPreloadInitialized() const noexcept {
    return m_devicePickerView != nullptr && m_devicePickerPreloadInitialized;
}

bool TrayController::IsDevicePickerVisibleOrTransitioning() const noexcept {
    return m_pickerFlyoutState.load() != PickerFlyoutState::Closed;
}

uint64_t TrayController::DevicePickerOpenedGeneration() const noexcept {
    return m_pickerOpenedGeneration.load();
}

bool TrayController::WaitForDevicePickerOpened(std::uint64_t previousGeneration,
                                               std::stop_token stop,
                                               std::chrono::steady_clock::time_point deadline) {
    std::unique_lock lock(m_pickerOpenedMutex);
    m_pickerOpenedChanged.wait_until(lock, std::move(stop), deadline, [&] {
        return m_isTearingDown.load() || m_pickerOpenedGeneration.load() != previousGeneration;
    });
    return m_pickerOpenedGeneration.load() != previousGeneration;
}

void TrayController::ReleaseDevicePicker() noexcept {
    try {
        if (m_isTearingDown.load() || !m_devicePickerView) {
            return;
        }

        auto dispatcher = m_mainWindow ? m_mainWindow.DispatcherQueue() : nullptr;
        if (!dispatcher || !dispatcher.HasThreadAccess()) {
            m_log.Trace(L"[TrayController] ERROR: ReleaseDevicePicker must run on the UI thread");
            return;
        }

        auto const flyoutState = m_pickerFlyoutState.load();
        if (flyoutState != PickerFlyoutState::Closed) {
            m_releaseDevicePickerPending = true;
            if (m_pickerFlyout && flyoutState != PickerFlyoutState::Closing) {
                TryHideDevicePicker();
            }
            return;
        }

        ReleaseDevicePickerOnUIThread();
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to request device picker release", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to request device picker release", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to request device picker release");
    }
}

void TrayController::ShowSettingsAfterPickerClosed() {
    m_openSettingsAfterPickerClosed = true;
    TryHideDevicePicker();
    if (m_openSettingsAfterPickerClosed && m_pickerFlyoutState.load() != PickerFlyoutState::Closing) {
        m_openSettingsAfterPickerClosed = false;
        if (auto controller = m_appController.lock())
            (void)controller->ShowSettings(apc::app::AppCommandContext::Detached());
    }
}

void TrayController::TryHideDevicePicker() noexcept {
    if (!m_pickerFlyout) return;

    auto const previousState = m_pickerFlyoutState.load();
    if (previousState == PickerFlyoutState::Closed || previousState == PickerFlyoutState::Closing) return;
    if (previousState == PickerFlyoutState::Opening) {
        m_hidePickerAfterOpen = true;
        m_log.Trace(L"[TrayController] Picker hide deferred until the flyout has opened");
        return;
    }

    auto restoreVisiblePresentation = [&]() noexcept {
        m_pickerFlyoutState.store(previousState);
        try {
            if (m_devicePickerView) {
                auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
                impl->SetPresentationActive(true);
                if (!impl->LoadDevices()) m_pickerRefreshPending = true;
            }
        } catch (...) {
            m_pickerRefreshPending = true;
        }
        NotifyResourceStateChanged(true);
    };

    m_pickerClosingTick = GetTickCount64();
    m_pickerFlyoutState.store(PickerFlyoutState::Closing);
    try {
        m_pickerFlyout.Hide();
    } catch (winrt::hresult_error const& ex) {
        restoreVisiblePresentation();
        m_log.Exception(L"[TrayController] ERROR: failed to hide device picker", ex);
    } catch (std::exception const& ex) {
        restoreVisiblePresentation();
        m_log.Exception(L"[TrayController] ERROR: failed to hide device picker", ex);
    } catch (...) {
        restoreVisiblePresentation();
        m_log.UnknownException(L"[TrayController] ERROR: failed to hide device picker");
    }
}

void TrayController::AbandonStuckDevicePicker() noexcept {
    // Late events of the abandoned flyout no longer match m_pickerFlyout, so its handlers ignore them.
    auto stuck = std::exchange(m_pickerFlyout, nullptr);
    m_pickerFlyoutState.store(PickerFlyoutState::Closed);
    m_hidePickerAfterOpen = false;
    m_pickerRefreshPending = false;
    m_openSettingsAfterPickerClosed = false;
    if (stuck) {
        try {
            stuck.Hide();
        } catch (...) {
        }
        try {
            // Detach the picker view so the next flyout can host it.
            stuck.Content(nullptr);
        } catch (...) {
            m_releaseDevicePickerPending = true;
        }
    }
    if (m_devicePickerView) {
        try {
            auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
            impl->SetPresentationActive(false);
            impl->CancelLoadDevices();
        } catch (...) {
            m_releaseDevicePickerPending = true;
        }
    }
    // A view still parented to the abandoned flyout cannot be reused; the next request creates a new one.
    if (m_releaseDevicePickerPending) ReleaseDevicePickerOnUIThread();
    if (m_hwnd && IsWindow(m_hwnd)) {
        SetWindowPos(m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    NotifyResourceStateChanged(false);
}

void TrayController::ReleaseDevicePickerOnUIThread() noexcept {
    if (!m_devicePickerView) {
        m_devicePickerPreloadInitialized = false;
        m_releaseDevicePickerPending = false;
        return;
    }

    try {
        auto dispatcher = m_mainWindow ? m_mainWindow.DispatcherQueue() : nullptr;
        if (!dispatcher || !dispatcher.HasThreadAccess()) {
            m_log.Trace(L"[TrayController] ERROR: picker release attempted outside the UI thread");
            return;
        }
        auto impl = m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
        impl->PrepareForRelease();
        m_devicePickerView = nullptr;
        m_devicePickerPreloadInitialized = false;
        m_releaseDevicePickerPending = false;
        m_pickerRefreshPending = false;
        m_log.Trace(L"[TrayController] Device picker released");
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to release device picker", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] ERROR: failed to release device picker", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] ERROR: failed to release device picker");
    }
}

Controls::Flyout TrayController::CreatePickerFlyout() {
    if (!m_devicePickerView) {
        throw winrt::hresult_invalid_argument(L"Cannot create a picker flyout without content");
    }
    Controls::Flyout flyout;
    flyout.ShouldConstrainToRootBounds(false);
    if (m_useSystemBackdropEffects->load(std::memory_order_relaxed)) {
        flyout.SystemBackdrop(winrt::Microsoft::UI::Xaml::Media::DesktopAcrylicBackdrop());
    }
    flyout.Content(m_devicePickerView);

    auto weak = weak_from_this();
    flyout.Opened([weak, log = m_log](auto const& sender, auto&) noexcept {
        try {
            auto self = weak.lock();
            auto openedFlyout = sender.template try_as<Controls::Flyout>();
            if (self && !self->m_isTearingDown.load() && openedFlyout && self->m_pickerFlyout == openedFlyout) {
                self->m_pickerFlyoutState.store(PickerFlyoutState::Open);
                {
                    std::scoped_lock lock(self->m_pickerOpenedMutex);
                    self->m_pickerOpenedGeneration.fetch_add(1);
                }
                self->m_pickerOpenedChanged.notify_all();
                if (std::exchange(self->m_pickerRefreshPending, false)) {
                    if (!self->RefreshDevicePickerState()) self->m_pickerRefreshPending = true;
                }
                apc::ui::ApplyFlyoutPresenterStyle(
                    self->m_pickerFlyout.Content().as<winrt::Microsoft::UI::Xaml::DependencyObject>(),
                    self->m_useSystemBackdropEffects->load(std::memory_order_relaxed),
                    self->m_log);
                if (std::exchange(self->m_hidePickerAfterOpen, false)) self->TryHideDevicePicker();
            }
        } catch (winrt::hresult_error const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout opened handler failed", ex);
        } catch (std::exception const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout opened handler failed", ex);
        } catch (...) {
            log.UnknownException(L"[TrayController] ERROR: Picker flyout opened handler failed");
        }
    });

    flyout.Closing([weak, log = m_log](auto const& sender, auto&) noexcept {
        try {
            auto self = weak.lock();
            auto closingFlyout = sender.template try_as<Controls::Flyout>();
            if (!self || self->m_isTearingDown.load() || !closingFlyout || self->m_pickerFlyout != closingFlyout) {
                return;
            }
            if (self->m_pickerFlyoutState.exchange(PickerFlyoutState::Closing) != PickerFlyoutState::Closing) {
                self->m_pickerClosingTick = GetTickCount64();
            }
            if (self->m_devicePickerView) {
                auto impl =
                    self->m_devicePickerView.as<winrt::AudioPlaybackConnector2::implementation::DevicePickerView>();
                impl->SetPresentationActive(false);
                impl->CancelLoadDevices();
            }
        } catch (winrt::hresult_error const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout closing handler failed", ex);
        } catch (std::exception const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout closing handler failed", ex);
        } catch (...) {
            log.UnknownException(L"[TrayController] ERROR: Picker flyout closing handler failed");
        }
    });

    flyout.Closed([weak, log = m_log](auto const& sender, auto&) noexcept {
        try {
            auto self = weak.lock();
            auto closedFlyout = sender.template try_as<Controls::Flyout>();
            if (!self || self->m_isTearingDown.load() || !closedFlyout || self->m_pickerFlyout != closedFlyout) {
                return;
            }
            log.Trace(L"[TrayController] Picker flyout closed");
            auto const leftButtonDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            if (leftButtonDown && self->IsCursorOverTrayIcon()) {
                self->m_lastPickerClosedOverTrayIconTick = GetTickCount64();
                self->m_suppressNextTraySelectAfterPickerClosedOverTrayIcon = true;
            }
            if (self->m_hwnd && IsWindow(self->m_hwnd)) {
                SetWindowPos(self->m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            self->m_pickerFlyoutState.store(PickerFlyoutState::Closed);
            self->m_pickerFlyout = nullptr;
            self->m_pickerRefreshPending = false;
            self->m_hidePickerAfterOpen = false;
            self->NotifyResourceStateChanged(false);
            if (self->m_releaseDevicePickerPending) {
                self->ReleaseDevicePickerOnUIThread();
            }
            if (std::exchange(self->m_openSettingsAfterPickerClosed, false)) {
                if (auto controller = self->m_appController.lock())
                    (void)controller->ShowSettings(apc::app::AppCommandContext::Detached());
            }
        } catch (winrt::hresult_error const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout closed handler failed", ex);
        } catch (std::exception const& ex) {
            log.Exception(L"[TrayController] ERROR: Picker flyout closed handler failed", ex);
        } catch (...) {
            log.UnknownException(L"[TrayController] ERROR: Picker flyout closed handler failed");
        }
    });

    return flyout;
}

void TrayController::NotifyResourceStateChanged(bool userInteraction) noexcept {
    if (!m_resourceStateChangedCallback) return;
    try {
        m_resourceStateChangedCallback(userInteraction);
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] resource-state callback failed", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] resource-state callback failed", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] resource-state callback failed");
    }
}

bool TrayController::IsCursorOverTrayIcon() const {
    if (!m_trayIcon) return false;

    POINT cursor{};
    if (!GetCursorPos(&cursor)) return false;

    auto rect = m_trayIcon->GetIconRect();
    if (!rect) return false;

    return PtInRect(&*rect, cursor) != FALSE;
}

void TrayController::LaunchBluetoothSettings() {
    try {
        auto op =
            winrt::Windows::System::Launcher::LaunchUriAsync(winrt::Windows::Foundation::Uri(L"ms-settings:bluetooth"));
        op.Completed([log = m_log](auto const& sender, auto const&) noexcept {
            try {
                if (!sender.GetResults()) {
                    log.Trace(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed");
                }
            } catch (winrt::hresult_error const& ex) {
                log.Exception(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed", ex);
            } catch (std::exception const& ex) {
                log.Exception(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed", ex);
            } catch (...) {
                log.UnknownException(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed");
            }
        });
    } catch (winrt::hresult_error const& ex) {
        m_log.Exception(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed", ex);
    } catch (std::exception const& ex) {
        m_log.Exception(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed", ex);
    } catch (...) {
        m_log.UnknownException(L"[TrayController] LaunchUriAsync(ms-settings:bluetooth) failed");
    }
}
