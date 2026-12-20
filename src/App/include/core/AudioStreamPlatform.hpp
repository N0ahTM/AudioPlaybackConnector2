#pragma once

#include <core/AudioStreamRecoveryPolicy.hpp>

#include <memory>
#include <string>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Audio Stream Platform /////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace apc::audio {

// Reacquire the exact session across apartments, even if capture discovery temporarily loses the device.
// Instance identifiers can contain private information and must never be logged.
struct AudioStreamSession {
    std::wstring RenderEndpointId;
    std::wstring InstanceId;
};

struct AudioStreamObservation {
    AudioStreamSample Sample;
    AudioStreamSession Session;
    // Endpoint GUID only: safe to log, redacted by the diagnostics collector.
    std::wstring EndpointTag;
};

// Platform boundary for the A2DP sink capture endpoint that Windows creates for a connected device and for
// the loopback session the audio service renders it through. Calls are serialized by AudioStreamWatchdog and
// run with an initialized apartment; implementations keep no COM objects between calls.
class AudioStreamPlatform {
public:
    virtual ~AudioStreamPlatform() = default;

    // deviceId is the exact identifier used for AudioPlaybackConnection. A missing endpoint or session is a
    // normal result, not an error.
    [[nodiscard]] virtual AudioStreamObservation Observe(std::wstring const& deviceId) = 0;

    // Never substitute another session on the same device if the observed instance is unavailable.
    [[nodiscard]] virtual bool SetSessionMute(AudioStreamSession const& session, bool muted) = 0;
};

[[nodiscard]] std::unique_ptr<AudioStreamPlatform> CreateWindowsAudioStreamPlatform();

} // namespace apc::audio
