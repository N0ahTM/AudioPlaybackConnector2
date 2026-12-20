#include <core/AudioStreamPlatform.hpp>
#include <util/RuntimeApartment.hpp>

#include <windows.h>

#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Audio Stream Hardware Probe ///////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

// Manual hardware check, not a suite: prints what the Windows platform observes for one connected A2DP source.
// It only reads. Usage: CoreTests --probe-audio-stream "<device id from apc2ctl list --raw>"
int RunAudioStreamHardwareProbe(std::string_view deviceIdText) {
    util::RuntimeApartment apartment;
    if (!apartment.Ready()) {
        std::cerr << "Unable to initialize the apartment.\n";
        return 2;
    }
    std::wstring deviceId(deviceIdText.size(), L'\0');
    auto const converted = MultiByteToWideChar(CP_ACP,
                                               0,
                                               deviceIdText.data(),
                                               static_cast<int>(deviceIdText.size()),
                                               deviceId.data(),
                                               static_cast<int>(deviceId.size()));
    deviceId.resize(converted > 0 ? static_cast<std::size_t>(converted) : 0);
    if (deviceId.empty()) {
        std::cerr << "A device id is required.\n";
        return 2;
    }

    auto platform = apc::audio::CreateWindowsAudioStreamPlatform();
    bool found = false;
    for (int sample = 0; sample < 6; ++sample) {
        auto const observation = platform->Observe(deviceId);
        auto const& value = observation.Sample;
        found = found || value.EndpointFound;
        std::wcout << L"endpoint=" << value.EndpointFound << L" session=" << value.SessionFound << L" muted="
                   << value.SessionMuted << L" active="
                   << (value.SessionActive ? (*value.SessionActive ? L"1" : L"0") : L"unknown") << L" streaming="
                   << (value.IsStreaming ? (*value.IsStreaming ? L"1" : L"0") : L"unknown") << L" peak=" << value.Peak
                   << L" tag=" << observation.EndpointTag << L'\n';
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return found ? 0 : 1;
}
