#pragma once

#include <span>
#include <string>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Secondary Launch //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace apc::app {

// How Windows activated a process that found another instance already running.
enum class LaunchActivation {
    // Start menu, taskbar or a direct executable start, including a launch without activation arguments.
    Launch,
    StartupTask,
    // Any other activation kind, or a kind that could not be read.
    Other,
};

enum class SecondaryLaunchAction {
    ShowRunningInstance,
    ExitSilently,
};

// Only a user launch asks the running instance to show its picker. Startup task, notification (COM) and every
// other activation end silently, so a second start at sign-in never opens UI. arguments excludes the program.
[[nodiscard]] SecondaryLaunchAction ClassifySecondaryLaunch(LaunchActivation activation,
                                                            std::span<std::wstring const> arguments) noexcept;

// Runs on the entry thread before WinUI starts. Forwards a user launch to the running instance as the control
// command `show` and returns; it never starts another instance. A running instance that does not answer within
// the wait is left alone.
void HandleSecondaryLaunch() noexcept;

} // namespace apc::app
