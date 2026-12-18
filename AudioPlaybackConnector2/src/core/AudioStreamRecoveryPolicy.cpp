#include <core/AudioStreamRecoveryPolicy.hpp>

#include <algorithm>
#include <utility>

namespace apc::audio {
namespace {

using Policy = AudioStreamRecoveryPolicy;

AudioStreamDecision BeginKick(AudioStreamRecoveryState& state,
                              AudioStreamRecoveryState::TimePoint now,
                              AudioStreamKickReason reason) noexcept {
    state.Phase = AudioStreamPhase::KickMuted;
    state.PhaseSince = now;
    state.LastKickReason = reason;
    state.SilentSamples = 0;
    state.ConnectKickPending = false;
    if (reason == AudioStreamKickReason::Silence) {
        ++state.SilenceKicks;
    } else if (reason == AudioStreamKickReason::Manual) {
        state.SilenceKicks = 0;
        state.ExhaustionReported = false;
        state.NextSilenceKickAllowedAt = {};
    }
    return {.Action = AudioStreamAction::Mute,
            .Event = AudioStreamEvent::KickStarted,
            .NextWake = Policy::MuteProbeInterval};
}

AudioStreamDecision Observe(AudioStreamRecoveryState& state,
                            AudioStreamSample const& sample,
                            AudioStreamRecoveryState::TimePoint now,
                            bool manualRequest) noexcept {
    AudioStreamDecision decision{.NextWake = Policy::SampleInterval};

    if (!sample.EndpointFound || !sample.SessionFound) {
        state.SessionSeenAt.reset();
        state.SilentSamples = 0;
        state.WasStreaming = false;
        if (manualRequest) decision.Event = AudioStreamEvent::ManualSkippedNoSession;
        return decision;
    }
    if (!state.SessionSeenAt) state.SessionSeenAt = now;

    auto const isStreaming = sample.IsStreaming.value_or(false);
    if (isStreaming && !state.WasStreaming) {
        // A new streaming episode gets a fresh budget and has not delivered audio yet.
        state.HeardAudioThisEpisode = false;
        state.SilenceKicks = 0;
        state.ExhaustionReported = false;
        state.NextSilenceKickAllowedAt = {};
    }
    state.WasStreaming = isStreaming;

    if (sample.SessionMuted) {
        // Muted by the user: never touched, and the connect kick is not owed afterwards.
        state.SilentSamples = 0;
        state.ConnectKickPending = false;
        state.AwaitingRecovery = false;
        if (manualRequest) decision.Event = AudioStreamEvent::ManualSkippedMuted;
        return decision;
    }

    if (sample.Peak > Policy::SilencePeak) {
        state.SilentSamples = 0;
        state.SilenceKicks = 0;
        state.ExhaustionReported = false;
        state.NextSilenceKickAllowedAt = {};
        state.ConnectKickPending = false;
        state.HeardAudioThisEpisode = true;
        if (std::exchange(state.AwaitingRecovery, false)) {
            decision.Event = AudioStreamEvent::Recovered;
            decision.SinceRestart = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.LastKickEndedAt);
        }
        if (manualRequest) return BeginKick(state, now, AudioStreamKickReason::Manual);
        return decision;
    }

    if (manualRequest) return BeginKick(state, now, AudioStreamKickReason::Manual);

    if (state.ConnectKickPending) {
        if (now - *state.SessionSeenAt >= Policy::SessionSettle) {
            return BeginKick(state, now, AudioStreamKickReason::Connected);
        }
        return decision;
    }

    if (!isStreaming) {
        // The episode ended without audio; a later one is judged on its own.
        state.SilentSamples = 0;
        state.AwaitingRecovery = false;
        return decision;
    }
    if (state.HeardAudioThisEpisode) {
        // The capture path worked in this episode, so this silence comes from the source.
        state.SilentSamples = 0;
        return decision;
    }

    ++state.SilentSamples;
    if (state.SilentSamples < Policy::SilentSamplesBeforeKick) return decision;
    if (state.SilenceKicks >= Policy::MaxSilenceKicks) {
        state.SilentSamples = Policy::SilentSamplesBeforeKick;
        state.AwaitingRecovery = false;
        if (!std::exchange(state.ExhaustionReported, true)) decision.Event = AudioStreamEvent::Exhausted;
        return decision;
    }
    if (now < state.NextSilenceKickAllowedAt) {
        state.SilentSamples = Policy::SilentSamplesBeforeKick;
        return decision;
    }
    return BeginKick(state, now, AudioStreamKickReason::Silence);
}

} // namespace

AudioStreamDecision AudioStreamRecoveryPolicy::Step(AudioStreamRecoveryState& state,
                                                    AudioStreamSample const& sample,
                                                    AudioStreamRecoveryState::TimePoint now,
                                                    bool manualRequest) noexcept {
    switch (state.Phase) {
        case AudioStreamPhase::KickMuted: {
            auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.PhaseSince);
            auto const stopped = sample.SessionActive.has_value() && !*sample.SessionActive;
            if (elapsed < MuteHold && sample.EndpointFound && sample.SessionFound && !stopped) {
                return {.NextWake = std::min(MuteProbeInterval, MuteHold - elapsed)};
            }
            state.Phase = AudioStreamPhase::KickSettling;
            state.PhaseSince = now;
            state.LastKickEndedAt = now;
            return {.Action = AudioStreamAction::Unmute, .NextWake = UnmuteSettle};
        }
        case AudioStreamPhase::KickSettling: {
            auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.PhaseSince);
            if (elapsed < UnmuteSettle) return {.NextWake = UnmuteSettle - elapsed};
            state.Phase = AudioStreamPhase::Observing;
            state.PhaseSince = now;
            state.SilentSamples = 0;
            if (state.LastKickReason == AudioStreamKickReason::Silence) {
                state.AwaitingRecovery = true;
                if (state.SilenceKicks < MaxSilenceKicks) {
                    state.NextSilenceKickAllowedAt = now + SilenceKickGaps[state.SilenceKicks - 1];
                }
            }
            return Observe(state, sample, now, manualRequest);
        }
        case AudioStreamPhase::Observing: break;
    }
    return Observe(state, sample, now, manualRequest);
}

AudioStreamHealth AudioStreamRecoveryPolicy::Health(AudioStreamRecoveryState const& state) noexcept {
    if (state.Phase != AudioStreamPhase::Observing) {
        return state.LastKickReason == AudioStreamKickReason::Connected ? AudioStreamHealth::Normal
                                                                        : AudioStreamHealth::Restarting;
    }
    // WasStreaming ends both states when the source suspends or the session disappears.
    if (!state.WasStreaming) return AudioStreamHealth::Normal;
    if (state.AwaitingRecovery) return AudioStreamHealth::Restarting;
    return state.ExhaustionReported ? AudioStreamHealth::Silent : AudioStreamHealth::Normal;
}

} // namespace apc::audio
