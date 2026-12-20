#pragma once

#include <core/AudioStreamPlatform.hpp>
#include <util/Logger.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Audio Stream Watchdog /////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace apc::audio {

// One-shot timer owned by the watchdog state. Arm replaces a pending due time. The wake callback must never
// run inline from Arm. Destruction disarms and may run on the wake callback's own thread.
class AudioStreamTimer {
public:
    virtual ~AudioStreamTimer() = default;
    virtual void Arm(std::chrono::milliseconds delay) noexcept = 0;
};

struct AudioStreamWatchdogDependencies {
    using Wake = std::function<void()>;

    util::LogSink Log;
    // Called from a wake after Health() changed. It must only schedule work: never wait, never call back into
    // the watchdog and never throw.
    std::function<void()> HealthChanged;
    // Null members use the Windows defaults.
    std::unique_ptr<AudioStreamPlatform> Platform;
    std::function<std::unique_ptr<AudioStreamTimer>(Wake)> CreateTimer;
    std::function<std::chrono::steady_clock::time_point()> Now;
};

// Detects an A2DP sink stream that the source is sending but Windows does not deliver (issue #1) and restarts
// the capture pin by muting and unmuting the loopback session. Reconcile and RequestKick only record intent and
// arm the timer; all platform work runs on the timer callback, one wake at a time.
class AudioStreamWatchdog {
public:
    explicit AudioStreamWatchdog(AudioStreamWatchdogDependencies dependencies = {});
    ~AudioStreamWatchdog();

    AudioStreamWatchdog(AudioStreamWatchdog const&) = delete;
    AudioStreamWatchdog& operator=(AudioStreamWatchdog const&) = delete;

    // Replaces the set of connected devices. Safe on the device context: no platform call, no waiting.
    void Reconcile(std::vector<std::wstring> connectedDeviceIds);

    // Requests one mute/unmute cycle for each listed device that is currently watched. Returns how many
    // requests were admitted; it does not wait for the cycle.
    std::size_t RequestKick(std::vector<std::wstring> const& deviceIds);

    // Stops observing until Resume and returns without waiting or calling the platform: the running wake, or the
    // one armed here, unmutes every session this watchdog muted. Safe on the UI thread during a power suspend.
    void Quiesce() noexcept;
    void Resume() noexcept;

    // Terminal Quiesce.
    void Stop() noexcept;

    // AwaitingAudio before Silent before Normal across the watched devices, as of the last wake.
    [[nodiscard]] AudioStreamHealth Health() const noexcept;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace apc::audio
