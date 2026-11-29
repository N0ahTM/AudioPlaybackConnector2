#pragma once

#include <core/AudioStreamRecoveryPolicy.hpp>

#include <memory>
#include <string>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Audio Stream Platform /////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace apc::audio {

struct AudioStreamObservation {
    AudioStreamSample Sample;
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

    // Returns false when the session could not be found or changed.
    [[nodiscard]] virtual bool SetSessionMute(std::wstring const& deviceId, bool muted) = 0;
};

[[nodiscard]] std::unique_ptr<AudioStreamPlatform> CreateWindowsAudioStreamPlatform();

} // namespace apc::audio
