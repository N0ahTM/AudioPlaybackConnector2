#include <pch.h>
#include <windows.h>

#include <app/SecondaryLaunch.hpp>
#include <app/SingleInstanceGuard.hpp>
#include <ui/App/App.xaml.h>

#include <string_view>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Entry Point ///////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace {
constexpr std::wstring_view c_singleInstanceMutexName = L"AudioPlaybackConnector2_SingleInstance_v2";
} // namespace

// Replaces the XAML generated entry point (DISABLE_XAML_GENERATED_MAIN). A process that exits after WinUI has
// initialized its thread fails fast in the Windows App SDK teardown (CoreMessaging, c0000602), so the
// single-instance decision runs before Application::Start and a second instance returns without XAML. The guard
// lives on this frame for the whole message loop.
int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    SingleInstanceGuard instance;
    if (!instance.TryAcquire(c_singleInstanceMutexName)) {
        apc::app::HandleSecondaryLaunch();
        return 0;
    }

    winrt::Microsoft::UI::Xaml::Application::Start(
        [](auto&&) { winrt::make<winrt::AudioPlaybackConnector2::implementation::App>(); });
    return 0;
}
