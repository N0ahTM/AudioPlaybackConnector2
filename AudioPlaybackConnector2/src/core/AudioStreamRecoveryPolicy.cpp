#include <core/AudioStreamRecoveryPolicy.hpp>

#include <algorithm>
#include <utility>

namespace apc::audio {
namespace {

using Policy = AudioStreamRecoveryPolicy;

// Keeps the episode transitions that the same sample reported in decision.
AudioStreamDecision BeginKick(AudioStreamRecoveryState& state,
                              AudioStreamRecoveryState::TimePoint now,
                              AudioStreamKickReason reason,
                              AudioStreamDecision decision) noexcept {
    state.Phase = AudioStreamPhase::KickMuted;
    state.PhaseSince = now;
    state.LastKickReason = reason;
    state.SilentSince.reset();
    state.ConnectKickPending = false;
    if (reason == AudioStreamKickReason::Silence) {
        ++state.SilenceKicks;
    } else if (reason == AudioStreamKickReason::Manual) {
        state.SilenceKicks = 0;
        state.ExhaustionReported = false;
        state.NextSilenceKickAllowedAt = {};
    }
    decision.Action = AudioStreamAction::Mute;
    decision.Event = AudioStreamEvent::KickStarted;
    decision.NextWake = Policy::MuteProbeInterval;
    return decision;
}

AudioStreamDecision Observe(AudioStreamRecoveryState& state,
                            AudioStreamSample const& sample,
                            AudioStreamRecoveryState::TimePoint now,
                            bool manualRequest) noexcept {
    AudioStreamDecision decision{.NextWake = Policy::SampleInterval};

    if (!sample.EndpointFound || !sample.SessionFound) {
        decision = Policy::EndEpisode(state, now);
        state.SessionSeenAt.reset();
        state.UserMuted = false;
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
        state.SilentSince.reset();
        state.StreamingSince = now;
        decision.StreamStarted = true;
    } else if (!isStreaming && state.WasStreaming) {
        decision = Policy::EndEpisode(state, now);
    }
    state.WasStreaming = isStreaming;
    state.UserMuted = sample.SessionMuted;

    if (sample.SessionMuted) {
        // Muted by the user: never touched, and the connect kick is not owed afterwards.
        state.SilentSince.reset();
        state.ConnectKickPending = false;
        state.AwaitingRecovery = false;
        if (manualRequest) decision.Event = AudioStreamEvent::ManualSkippedMuted;
        return decision;
    }

    if (sample.Peak > Policy::SilencePeak) {
        if (isStreaming && !state.HeardAudioThisEpisode) {
            decision.AudioArrived = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.StreamingSince);
            decision.RestartsBeforeAudio = state.SilenceKicks;
        }
        state.SilentSince.reset();
        state.SilenceKicks = 0;
        state.ExhaustionReported = false;
        state.NextSilenceKickAllowedAt = {};
        state.ConnectKickPending = false;
        state.HeardAudioThisEpisode = true;
        if (std::exchange(state.AwaitingRecovery, false)) {
            decision.Event = AudioStreamEvent::Recovered;
            decision.SinceRestart = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.LastKickEndedAt);
        }
        if (manualRequest) return BeginKick(state, now, AudioStreamKickReason::Manual, decision);
        return decision;
    }

    if (manualRequest) return BeginKick(state, now, AudioStreamKickReason::Manual, decision);

    if (state.ConnectKickPending) {
        if (now - *state.SessionSeenAt >= Policy::SessionSettle) {
            return BeginKick(state, now, AudioStreamKickReason::Connected, decision);
        }
        // A stream that starts together with the connection waits for its audio like any other.
        if (isStreaming) decision.NextWake = Policy::AwaitingSampleInterval;
        return decision;
    }

    if (!isStreaming) {
        // The episode ended without audio; a later one is judged on its own.
        state.SilentSince.reset();
        state.AwaitingRecovery = false;
        return decision;
    }
    if (state.HeardAudioThisEpisode) {
        // The capture path worked in this episode, so this silence comes from the source.
        state.SilentSince.reset();
        return decision;
    }

    // The episode still waits for its first audio: sample faster so that audio is confirmed quickly.
    if (!state.SilentSince) state.SilentSince = now;
    if (!state.ExhaustionReported) decision.NextWake = Policy::AwaitingSampleInterval;
    if (now - *state.SilentSince < Policy::SilenceBeforeKick) return decision;
    if (state.SilenceKicks >= Policy::MaxSilenceKicks) {
        state.AwaitingRecovery = false;
        if (!std::exchange(state.ExhaustionReported, true)) decision.Event = AudioStreamEvent::Exhausted;
        decision.NextWake = Policy::SampleInterval;
        return decision;
    }
    if (now < state.NextSilenceKickAllowedAt) return decision;
    return BeginKick(state, now, AudioStreamKickReason::Silence, decision);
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
            state.SilentSince.reset();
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

AudioStreamDecision AudioStreamRecoveryPolicy::EndEpisode(AudioStreamRecoveryState& state,
                                                          AudioStreamRecoveryState::TimePoint now) noexcept {
    AudioStreamDecision decision{.NextWake = SampleInterval};
    state.SilentSince.reset();
    state.AwaitingRecovery = false;
    if (std::exchange(state.WasStreaming, false)) {
        decision.StreamEnded = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.StreamingSince);
        decision.StreamEndedAudible = state.HeardAudioThisEpisode;
    }
    return decision;
}

AudioStreamHealth AudioStreamRecoveryPolicy::Health(AudioStreamRecoveryState const& state) noexcept {
    // Only a streaming episode without audio so far waits. WasStreaming ends both states when the source suspends or
    // the session disappears, so a device that is connected but not playing never waits.
    auto const awaiting = state.WasStreaming && !state.HeardAudioThisEpisode && !state.UserMuted;
    if (state.Phase != AudioStreamPhase::Observing) {
        // The routine restart after connecting is not shown on its own, only while a stream waits for audio.
        return awaiting || state.LastKickReason != AudioStreamKickReason::Connected ? AudioStreamHealth::AwaitingAudio
                                                                                    : AudioStreamHealth::Normal;
    }
    if (!awaiting) return AudioStreamHealth::Normal;
    return state.ExhaustionReported ? AudioStreamHealth::Silent : AudioStreamHealth::AwaitingAudio;
}

} // namespace apc::audio
