#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Audio Stream Recovery Policy //////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace apc::audio {

// One observation of the A2DP sink capture endpoint and its loopback session.
struct AudioStreamSample {
    bool EndpointFound = false;
    bool SessionFound = false;
    bool SessionMuted = false;
    // True while the audio service renders the session, false once it has stopped the session's stream, empty when
    // the state could not be read.
    std::optional<bool> SessionActive;
    // Jack state of the endpoint: true while the source streams, false while it is suspended,
    // empty when the driver does not report it.
    std::optional<bool> IsStreaming;
    float Peak = 0.0F;
};

enum class AudioStreamAction {
    None,
    Mute,
    Unmute,
};

enum class AudioStreamPhase {
    Observing,
    KickMuted,
    KickSettling,
};

enum class AudioStreamKickReason {
    None,
    Connected,
    Silence,
    Manual,
};

enum class AudioStreamEvent {
    None,
    KickStarted,
    Recovered,
    Exhausted,
    ManualSkippedMuted,
    ManualSkippedNoSession,
};

// What the tray shows for a watched device.
enum class AudioStreamHealth {
    Normal,
    // The source streams but this episode has not delivered audio yet: the stream is starting, a silence restart
    // runs or the next one is due. A manual restart is shown the same way. A device that is connected but does not
    // stream, a session the user muted and the routine restart after each connection on its own stay Normal.
    AwaitingAudio,
    // The source still streams, nothing was audible in this episode and every silence restart failed.
    Silent,
};

// Owned by the caller; one instance per watched device.
struct AudioStreamRecoveryState {
    using TimePoint = std::chrono::steady_clock::time_point;

    AudioStreamPhase Phase = AudioStreamPhase::Observing;
    AudioStreamKickReason LastKickReason = AudioStreamKickReason::None;
    TimePoint PhaseSince{};
    TimePoint NextSilenceKickAllowedAt{};
    TimePoint LastKickEndedAt{};
    TimePoint StreamingSince{};
    std::optional<TimePoint> SessionSeenAt;
    // First sample of the current silence in a streaming episode that has not delivered audio.
    std::optional<TimePoint> SilentSince;
    std::size_t SilenceKicks = 0;
    bool ConnectKickPending = true;
    bool WasStreaming = false;
    bool UserMuted = false;
    // Audio arrived since the current streaming episode began. Later silence in the same episode is content
    // (a pause before the source suspends, a gap between tracks), not a stalled capture path.
    bool HeardAudioThisEpisode = false;
    bool AwaitingRecovery = false;
    bool ExhaustionReported = false;
};

struct AudioStreamDecision {
    AudioStreamAction Action = AudioStreamAction::None;
    AudioStreamEvent Event = AudioStreamEvent::None;
    std::chrono::milliseconds NextWake{};
    // For Recovered: time between the end of the restart and the first audible sample.
    std::chrono::milliseconds SinceRestart{};

    // Streaming episode transitions observed by this sample, reported next to Event so that every stream can be
    // traced in the log.
    bool StreamStarted = false;
    // Time from the start of the episode to its first audible sample, and the silence restarts before it.
    std::optional<std::chrono::milliseconds> AudioArrived;
    std::size_t RestartsBeforeAudio = 0;
    // Duration of the episode that ended, by suspend or by the session disappearing, and whether it delivered audio.
    std::optional<std::chrono::milliseconds> StreamEnded;
    bool StreamEndedAudible = false;
};

class AudioStreamRecoveryPolicy {
public:
    static constexpr float SilencePeak = 0.00001F;
    static constexpr std::chrono::milliseconds SampleInterval{1000};
    // While a streaming episode waits for its first audio, so that the tray confirms audio quickly.
    static constexpr std::chrono::milliseconds AwaitingSampleInterval{250};
    static constexpr std::chrono::milliseconds SessionSettle{1000};
    // Muting the session makes the audio service stop its stream, which pauses the capture pin; unmuting starts it
    // again. The stop was measured 1 to 14 ms after the mute and audio back about 175 ms after the unmute, so the
    // mute ends as soon as the session reports its stream stopped. MuteHold bounds it when the state is unreadable
    // or the stop never comes.
    static constexpr std::chrono::milliseconds MuteProbeInterval{20};
    static constexpr std::chrono::milliseconds MuteHold{1000};
    static constexpr std::chrono::milliseconds UnmuteSettle{500};
    // Silence measured from the first silent sample of a streaming episode without audio. A source starting with a
    // short silence is not restarted, and a stream that stays silent is shown as silent after both restarts, about
    // eight seconds after it started.
    static constexpr std::chrono::milliseconds SilenceBeforeKick{2000};
    static constexpr std::size_t MaxSilenceKicks = 2;
    static constexpr std::array<std::chrono::milliseconds, MaxSilenceKicks - 1> SilenceKickGaps{
        std::chrono::milliseconds{3000}};

    AudioStreamRecoveryPolicy() = delete;

    // The caller owns the state, the clock and the timer. A Mute action is only returned for a
    // session that this sample reported as present and unmuted.
    [[nodiscard]] static AudioStreamDecision Step(AudioStreamRecoveryState& state,
                                                  AudioStreamSample const& sample,
                                                  AudioStreamRecoveryState::TimePoint now,
                                                  bool manualRequest) noexcept;

    // A device can leave the watched set before another sample arrives, including during a restart.
    [[nodiscard]] static AudioStreamDecision EndEpisode(AudioStreamRecoveryState& state,
                                                        AudioStreamRecoveryState::TimePoint now) noexcept;

    [[nodiscard]] static AudioStreamHealth Health(AudioStreamRecoveryState const& state) noexcept;
};

} // namespace apc::audio
