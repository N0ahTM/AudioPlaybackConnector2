#include "TestCheck.hpp"

#include <app/SecondaryLaunch.hpp>

#include <string>
#include <vector>

namespace {

using apc::app::ClassifySecondaryLaunch;
using apc::app::LaunchActivation;
using apc::app::SecondaryLaunchAction;

void TestUserLaunchShowsRunningInstance() {
    std::vector<std::wstring> const none;
    Check(ClassifySecondaryLaunch(LaunchActivation::Launch, none) == SecondaryLaunchAction::ShowRunningInstance,
          "a Start menu launch must show the running instance");

    std::vector<std::wstring> const unrelated{L"--verbose"};
    Check(ClassifySecondaryLaunch(LaunchActivation::Launch, unrelated) == SecondaryLaunchAction::ShowRunningInstance,
          "an unrelated launch argument must not suppress showing the running instance");
}

void TestNonUserActivationsExitSilently() {
    std::vector<std::wstring> const none;
    Check(ClassifySecondaryLaunch(LaunchActivation::StartupTask, none) == SecondaryLaunchAction::ExitSilently,
          "a startup task activation must never open UI in the running instance");
    Check(ClassifySecondaryLaunch(LaunchActivation::Other, none) == SecondaryLaunchAction::ExitSilently,
          "an unknown activation must end silently");
}

void TestComActivationArgumentsExitSilently() {
    for (auto const& argument : {std::wstring(L"----AppNotificationActivated:"),
                                 std::wstring(L"----appnotificationactivated:action=retry"),
                                 std::wstring(L"-Embedding"),
                                 std::wstring(L"/embedding")}) {
        std::vector<std::wstring> const arguments{argument};
        Check(ClassifySecondaryLaunch(LaunchActivation::Launch, arguments) == SecondaryLaunchAction::ExitSilently,
              "a COM server start for a notification must end silently");
    }

    std::vector<std::wstring> const lookalike{L"-EmbeddingX"};
    Check(ClassifySecondaryLaunch(LaunchActivation::Launch, lookalike) == SecondaryLaunchAction::ShowRunningInstance,
          "only the exact COM embedding switch is a server start");
}

} // namespace

int RunSecondaryLaunchTests() {
    TestUserLaunchShowsRunningInstance();
    TestNonUserActivationsExitSilently();
    TestComActivationArgumentsExitSilently();
    return g_failures;
}
