#include <app/SecondaryLaunch.hpp>

#include <control/CommandClient.hpp>
#include <control/CommandProtocol.hpp>
#include <control/Win32CommandTransport.hpp>

#include <windows.h>
#include <shellapi.h>
#include <wil/resource.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace apc::app {
namespace {

// The running instance may still be creating its control pipe; `show` then waits for the picker on its UI thread.
constexpr DWORD c_showConnectWaitMs = 5000;
constexpr DWORD c_showOverallTimeoutMs = 8000;

// COM starts the notification server with these arguments (Package.appxmanifest ExeServer).
constexpr std::wstring_view c_notificationActivationPrefix = L"----AppNotificationActivated:";
constexpr std::wstring_view c_comEmbeddingSwitches[]{L"-Embedding", L"/Embedding"};

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view text, std::wstring_view prefix) noexcept {
    return text.size() >= prefix.size() &&
           CompareStringOrdinal(
               text.data(), static_cast<int>(prefix.size()), prefix.data(), static_cast<int>(prefix.size()), TRUE) ==
               CSTR_EQUAL;
}

[[nodiscard]] bool IsComActivationArgument(std::wstring_view argument) noexcept {
    if (StartsWithIgnoreCase(argument, c_notificationActivationPrefix)) return true;
    for (auto const embedding : c_comEmbeddingSwitches) {
        if (argument.size() == embedding.size() && StartsWithIgnoreCase(argument, embedding)) return true;
    }
    return false;
}

// Forwards to an instance that is already running; a second start must never launch a third one.
class RunningInstanceTransport final : public control::client::Transport {
public:
    control::client::AttemptResult TrySendOnce(control::Request const& request,
                                               control::Response& response,
                                               DWORD waitMs,
                                               std::uint64_t overallDeadline,
                                               control::client::ServerIdentityPtr& observedServer,
                                               control::client::ServerIdentityPtr const& expectedServer) override {
        return m_transport.TrySendOnce(request, response, waitMs, overallDeadline, observedServer, expectedServer);
    }

    bool LaunchPackagedApp() override { return false; }

private:
    control::client::Win32CommandTransport m_transport;
};

[[nodiscard]] LaunchActivation CurrentActivation() noexcept {
    using winrt::Windows::ApplicationModel::Activation::ActivationKind;
    try {
        auto const activated = winrt::Windows::ApplicationModel::AppInstance::GetActivatedEventArgs();
        if (!activated) return LaunchActivation::Launch;
        switch (activated.Kind()) {
            case ActivationKind::Launch: return LaunchActivation::Launch;
            case ActivationKind::StartupTask: return LaunchActivation::StartupTask;
            default: return LaunchActivation::Other;
        }
    } catch (...) {
        return LaunchActivation::Other;
    }
}

[[nodiscard]] std::vector<std::wstring> CurrentArguments() {
    int count = 0;
    wil::unique_hlocal_ptr<PWSTR> argv(CommandLineToArgvW(GetCommandLineW(), &count));
    std::vector<std::wstring> arguments;
    if (!argv) return arguments;
    for (int index = 1; index < count; ++index) {
        arguments.emplace_back(argv.get()[index]);
    }
    return arguments;
}

} // namespace

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

SecondaryLaunchAction ClassifySecondaryLaunch(LaunchActivation activation,
                                              std::span<std::wstring const> arguments) noexcept {
    if (activation != LaunchActivation::Launch) return SecondaryLaunchAction::ExitSilently;
    for (auto const& argument : arguments) {
        if (IsComActivationArgument(argument)) return SecondaryLaunchAction::ExitSilently;
    }
    return SecondaryLaunchAction::ShowRunningInstance;
}

void HandleSecondaryLaunch() noexcept {
    try {
        auto const arguments = CurrentArguments();
        if (ClassifySecondaryLaunch(CurrentActivation(), arguments) != SecondaryLaunchAction::ShowRunningInstance) {
            return;
        }
        control::Request request{.Command = control::CommandType::Show,
                                 .CorrelationId = control::client::CreateCorrelationId()};
        control::Response response;
        RunningInstanceTransport transport;
        static_cast<void>(
            control::client::SendRequest(transport, request, response, c_showConnectWaitMs, 0, c_showOverallTimeoutMs));
    } catch (...) {
        // The running instance is unaffected; this process only leaves.
    }
}

} // namespace apc::app
