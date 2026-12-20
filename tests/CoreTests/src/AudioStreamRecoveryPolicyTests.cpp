#include "TestCheck.hpp"

#include <core/AudioStreamRecoveryPolicy.hpp>

#include <chrono>
#include <iostream>
#include <optional>

namespace {

using namespace std::chrono_literals;
using apc::audio::AudioStreamAction;
using apc::audio::AudioStreamEvent;
using apc::audio::AudioStreamKickReason;
using apc::audio::AudioStreamPhase;
using apc::audio::AudioStreamRecoveryPolicy;
using apc::audio::AudioStreamRecoveryState;
using apc::audio::AudioStreamSample;

constexpr AudioStreamSample c_noSession{};
constexpr AudioStreamSample c_paused{.EndpointFound = true, .SessionFound = true, .IsStreaming = false};
constexpr AudioStreamSample c_stalled{.EndpointFound = true, .SessionFound = true, .IsStreaming = true};
constexpr AudioStreamSample c_playing{.EndpointFound = true, .SessionFound = true, .IsStreaming = true, .Peak = 0.05F};
constexpr AudioStreamSample c_userMuted{
    .EndpointFound = true, .SessionFound = true, .SessionMuted = true, .IsStreaming = true};

struct Harness {
    AudioStreamRecoveryState State;
    AudioStreamRecoveryState::TimePoint Now{};

    apc::audio::AudioStreamDecision Step(AudioStreamSample const& sample, bool manual = false) {
        auto const decision = AudioStreamRecoveryPolicy::Step(State, sample, Now, manual);
        Now += decision.NextWake;
        return decision;
    }

    // Drives one complete mute/unmute cycle that the previous step started. A sample without a session state keeps
    // the mute until MuteHold.
    void FinishKick(AudioStreamSample const& sample) {
        auto const mutedAt = Now - AudioStreamRecoveryPolicy::MuteProbeInterval;
        auto action = AudioStreamAction::None;
        for (int i = 0; i < 100 && action == AudioStreamAction::None; ++i) {
            auto const at = Now;
            action = Step(sample).Action;
            if (action == AudioStreamAction::Unmute) {
                Check(at - mutedAt <= AudioStreamRecoveryPolicy::MuteHold, "the mute must never outlast MuteHold");
            }
        }
        Check(action == AudioStreamAction::Unmute, "the mute hold must end with an unmute");
        Check(State.Phase == AudioStreamPhase::KickSettling, "unmuting must enter the settling phase");
    }

    // Steps a silent sample until the policy mutes. Returns the silence before the mute, empty if none came in time.
    std::optional<std::chrono::milliseconds> SilenceUntilKick(AudioStreamSample const& sample) {
        auto const start = Now;
        while (Now - start <= 60s) {
            auto const at = Now;
            if (Step(sample).Action == AudioStreamAction::Mute) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(at - start);
            }
        }
        return std::nullopt;
    }

    void SkipConnectKick() {
        Check(Step(c_playing).Action == AudioStreamAction::None, "audible audio must not be interrupted");
        Check(!State.ConnectKickPending, "audible audio must settle the connect kick");
    }
};

void TestConnectKickWaitsForTheSession() {
    Harness h;
    for (int i = 0; i < 5; ++i) {
        Check(h.Step(c_noSession).Action == AudioStreamAction::None, "nothing may be muted without a session");
    }
    Check(h.State.ConnectKickPending, "the connect kick must stay owed until the session exists");
    Check(h.Step(c_paused).Action == AudioStreamAction::None, "a new session must settle before the connect kick");
    auto const kick = h.Step(c_paused);
    Check(kick.Action == AudioStreamAction::Mute && kick.Event == AudioStreamEvent::KickStarted,
          "a settled silent session must get the connect kick even while the source is paused");
    Check(h.State.LastKickReason == AudioStreamKickReason::Connected, "the first kick must be the connect kick");
    Check(kick.NextWake == AudioStreamRecoveryPolicy::MuteProbeInterval,
          "the muted session must be probed for its stopped stream");
    h.FinishKick(c_paused);
    Check(h.Step(c_paused).Action == AudioStreamAction::None, "a paused source must not be kicked again");
    for (int i = 0; i < 20; ++i) {
        Check(h.Step(c_paused).Action == AudioStreamAction::None, "silence without streaming is correct");
    }
}

void TestAudibleAudioSkipsTheConnectKick() {
    Harness h;
    h.SkipConnectKick();
    for (int i = 0; i < 10; ++i) {
        Check(h.Step(c_playing).Action == AudioStreamAction::None, "healthy playback must never be kicked");
    }
}

void TestUserMutedSessionIsNeverTouched() {
    Harness h;
    for (int i = 0; i < 10; ++i) {
        auto const decision = h.Step(c_userMuted);
        Check(decision.Action == AudioStreamAction::None, "a user-muted session must not be changed");
    }
    Check(!h.State.ConnectKickPending, "a user mute must cancel the owed connect kick");
    auto const manual = h.Step(c_userMuted, true);
    Check(manual.Action == AudioStreamAction::None && manual.Event == AudioStreamEvent::ManualSkippedMuted,
          "a manual request must not unmute a user-muted session");
    auto const silence = h.SilenceUntilKick(c_stalled);
    Check(silence && *silence >= AudioStreamRecoveryPolicy::SilenceBeforeKick,
          "after the user unmutes, detection must start from zero and a lasting stall must be kicked");
    Check(h.State.LastKickReason == AudioStreamKickReason::Silence, "the kick must not be the cancelled connect kick");
}

// Ends the audible episode that SkipConnectKick started, so the next streaming sample begins a new one.
void EndEpisode(Harness& h) {
    Check(h.Step(c_paused).Action == AudioStreamAction::None, "a suspended source must not be kicked");
}

void TestStalledStreamIsKickedAndRecovers() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    auto const silence = h.SilenceUntilKick(c_stalled);
    Check(silence && *silence >= AudioStreamRecoveryPolicy::SilenceBeforeKick &&
              *silence <
                  AudioStreamRecoveryPolicy::SilenceBeforeKick + AudioStreamRecoveryPolicy::AwaitingSampleInterval,
          "a stream without audio must be kicked as soon as its silence lasted SilenceBeforeKick");
    Check(h.State.LastKickReason == AudioStreamKickReason::Silence, "the kick must be attributed to silence");
    h.FinishKick(c_stalled);
    auto const recovered = h.Step(c_playing);
    Check(recovered.Action == AudioStreamAction::None && recovered.Event == AudioStreamEvent::Recovered &&
              recovered.SinceRestart == AudioStreamRecoveryPolicy::UnmuteSettle,
          "audio after a silence kick must be reported as recovered with the time since the restart");
    Check(h.State.SilenceKicks == 0, "recovery must restore the kick budget");
}

void TestSilenceAfterAudioInTheSameEpisodeIsContent() {
    Harness h;
    h.SkipConnectKick();
    for (int i = 0; i < 60; ++i) {
        Check(h.Step(c_stalled).Action == AudioStreamAction::None,
              "silence after audible audio in the same streaming episode must not be kicked");
    }
    // The source suspends after a pause and later starts a new episode that delivers nothing.
    EndEpisode(h);
    Check(h.SilenceUntilKick(c_stalled).has_value(), "a new episode without any audio must be kicked");
}

void TestRecoveryIsNotReportedAcrossEpisodes() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    Check(h.SilenceUntilKick(c_stalled).has_value() && h.State.Phase == AudioStreamPhase::KickMuted,
          "the stalled episode must have been kicked");
    h.FinishKick(c_stalled);
    Check(h.Step(c_paused).Event == AudioStreamEvent::None, "a source that suspends after a kick is not a recovery");
    for (int i = 0; i < 5; ++i)
        (void)h.Step(c_paused);
    Check(h.Step(c_playing).Event == AudioStreamEvent::None,
          "audio in a later episode must not be attributed to an earlier restart");
}

void TestLostSessionCannotRecoverInTheNextEpisode() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    Check(h.SilenceUntilKick(c_stalled).has_value(), "the silent episode must be restarted");
    h.FinishKick(c_stalled);
    const auto lost = h.Step(c_noSession);
    Check(lost.StreamEnded.has_value() && !lost.StreamEndedAudible,
          "losing the session during recovery must close the silent episode");
    const auto next = h.Step(c_playing);
    Check(next.StreamStarted && next.AudioArrived == 0ms && next.RestartsBeforeAudio == 0 &&
              next.Event == AudioStreamEvent::None && next.SinceRestart == 0ms,
          "the first audio of a replacement session must not be attributed to an earlier restart");
}

void TestDigitalSilenceExhaustsTheBudget() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    std::size_t kicks = 0;
    std::size_t exhausted = 0;
    AudioStreamRecoveryState::TimePoint lastKickAt{};
    auto const started = h.Now;
    for (int i = 0; i < 400; ++i) {
        auto const before = h.Now;
        auto const decision = h.Step(c_stalled);
        if (decision.Action == AudioStreamAction::Mute) {
            if (kicks == 1) {
                Check(before - lastKickAt >= AudioStreamRecoveryPolicy::SilenceKickGaps[0],
                      "the second kick must respect the gap after the first");
            }
            lastKickAt = before;
            ++kicks;
        }
        if (decision.Event == AudioStreamEvent::Exhausted) {
            ++exhausted;
            // The unknown session state keeps each mute for MuteHold here; on Windows it ends within milliseconds.
            Check(before - started <= 8s + 2 * AudioStreamRecoveryPolicy::MuteHold,
                  "a silent stream must be shown as silent about eight seconds after it started");
        }
    }
    Check(kicks == AudioStreamRecoveryPolicy::MaxSilenceKicks && kicks == 2,
          "a stream of digital silence must cost two restarts");
    Check(exhausted == 1, "exhaustion must be reported exactly once per episode");
    Check(h.State.Phase == AudioStreamPhase::Observing, "an exhausted device must keep being observed");

    // A new streaming episode re-arms the budget.
    for (int i = 0; i < 3; ++i) {
        Check(h.Step(c_paused).Action == AudioStreamAction::None, "a paused source must not be kicked");
    }
    Check(h.SilenceUntilKick(c_stalled).has_value(), "a new streaming episode must be allowed to kick again");
}

void TestAStreamStartingWithTheConnectionIsConfirmedQuickly() {
    using apc::audio::AudioStreamHealth;
    Harness h;
    auto const first = h.Step(c_stalled);
    Check(first.StreamStarted && first.NextWake == AudioStreamRecoveryPolicy::AwaitingSampleInterval &&
              AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::AwaitingAudio,
          "a stream that starts with the connection must be sampled fast while the session settles");
    auto const audible = h.Step(c_playing);
    Check(audible.Action == AudioStreamAction::None &&
              audible.AudioArrived == AudioStreamRecoveryPolicy::AwaitingSampleInterval &&
              AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal && !h.State.ConnectKickPending,
          "its audio must be confirmed at the next fast sample and settle the connect kick");
}

void TestEveryStreamIsTraced() {
    Harness h;
    auto const started = h.Step(c_playing);
    Check(started.StreamStarted && started.AudioArrived == 0ms && started.RestartsBeforeAudio == 0,
          "a stream that starts with audio must report its start and its audio at once");
    auto const running = h.Step(c_playing);
    Check(!running.StreamStarted && !running.AudioArrived && !running.StreamEnded,
          "a running stream must not report a transition again");
    auto const ended = h.Step(c_paused);
    Check(ended.StreamEnded == 2 * AudioStreamRecoveryPolicy::SampleInterval && ended.StreamEndedAudible,
          "a suspended stream must report its duration and that it was audible");

    auto const silentStart = h.Now;
    auto const silent = h.Step(c_stalled);
    Check(silent.StreamStarted && !silent.AudioArrived, "a silent start must be reported without audio");
    Check(h.SilenceUntilKick(c_stalled).has_value(), "the silent stream must be restarted");
    h.FinishKick(c_stalled);
    auto const at = h.Now;
    auto const recovered = h.Step(c_playing);
    Check(recovered.Event == AudioStreamEvent::Recovered && recovered.AudioArrived == at - silentStart &&
              recovered.RestartsBeforeAudio == 1,
          "audio after a restart must report the time since the stream started and the restart before it");
    EndEpisode(h);

    static_cast<void>(h.Step(c_stalled));
    auto const unheard = h.Step(c_paused);
    Check(unheard.StreamEnded.has_value() && !unheard.StreamEndedAudible,
          "a stream that ends without audio must report that it stayed silent");

    static_cast<void>(h.Step(c_stalled));
    auto const lost = h.Step(c_noSession);
    Check(lost.StreamEnded.has_value(), "a session that disappears while streaming must end its stream");
    Check(!h.Step(c_noSession).StreamEnded, "a missing session must end its stream only once");
}

void TestOnlyAStreamWithoutAudioWaitsForIt() {
    using apc::audio::AudioStreamHealth;
    Harness h;
    // Long enough for the session settle, the connect kick with its full MuteHold and the settle after it.
    auto const idleUntil = h.Now + 5s;
    while (h.Now < idleUntil) {
        static_cast<void>(h.Step(c_paused));
        Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
              "a device that is connected but not playing must never wait for audio, not even during the connect kick");
    }
    Check(!h.State.ConnectKickPending && h.State.Phase == AudioStreamPhase::Observing,
          "the connect kick must be over before the stream starts");

    auto const starting = h.Step(c_stalled);
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::AwaitingAudio &&
              starting.NextWake == AudioStreamRecoveryPolicy::AwaitingSampleInterval,
          "a starting stream without audio must wait for it and be sampled faster");
    static_cast<void>(h.Step(c_playing));
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
          "the first audio must end the wait at once");
    for (int i = 0; i < 10; ++i) {
        auto const decision = h.Step(c_stalled);
        Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal &&
                  decision.NextWake == AudioStreamRecoveryPolicy::SampleInterval,
              "silence after audio in the same stream, such as the tail after a pause, must not wait");
    }

    EndEpisode(h);
    for (int i = 0; i < 10; ++i) {
        static_cast<void>(h.Step(c_userMuted));
        Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
              "a stream the user muted must not wait for audio");
    }
    AudioStreamSample const unknown{.EndpointFound = true, .SessionFound = true};
    for (int i = 0; i < 10; ++i) {
        static_cast<void>(h.Step(unknown));
        Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
              "an unreported jack state must not wait for audio");
    }
}

void TestManualRequest() {
    Harness h;
    auto const noSession = h.Step(c_noSession, true);
    Check(noSession.Action == AudioStreamAction::None && noSession.Event == AudioStreamEvent::ManualSkippedNoSession,
          "a manual request without a session must be reported and skipped");

    h.SkipConnectKick();
    auto const manual = h.Step(c_playing, true);
    Check(manual.Action == AudioStreamAction::Mute, "a manual request must kick even while audio is audible");
    Check(h.State.LastKickReason == AudioStreamKickReason::Manual, "the kick must be attributed to the request");
    auto const during = h.Step(c_playing, true);
    Check(during.Action != AudioStreamAction::Mute, "a request during a running kick must not start another one");
}

void TestLostSessionEndsTheMuteHoldImmediately() {
    Harness h;
    h.SkipConnectKick();
    Check(h.Step(c_playing, true).Action == AudioStreamAction::Mute, "the manual kick must start");
    auto const decision = h.Step(c_noSession);
    Check(decision.Action == AudioStreamAction::Unmute, "a vanished session must release the mute hold at once");
}

void TestMuteEndsOnceTheSessionStops() {
    AudioStreamSample rendering = c_playing;
    rendering.SessionActive = true;
    AudioStreamSample stopped = c_playing;
    stopped.SessionActive = false;

    Harness h;
    h.SkipConnectKick();
    auto const kick = h.Step(rendering, true);
    Check(kick.Action == AudioStreamAction::Mute && kick.NextWake == AudioStreamRecoveryPolicy::MuteProbeInterval,
          "a kick must probe the muted session after a short interval");
    auto const holding = h.Step(rendering);
    Check(holding.Action == AudioStreamAction::None && holding.NextWake == AudioStreamRecoveryPolicy::MuteProbeInterval,
          "a session that still renders must keep the mute and be probed again");
    Check(h.Step(stopped).Action == AudioStreamAction::Unmute,
          "the unmute must follow as soon as the session reports its stream stopped");

    Harness bounded;
    bounded.SkipConnectKick();
    Check(bounded.Step(rendering, true).Action == AudioStreamAction::Mute, "the manual kick must start");
    auto const mutedAt = bounded.Now - AudioStreamRecoveryPolicy::MuteProbeInterval;
    auto unmutedAt = mutedAt;
    for (int i = 0; i < 100 && unmutedAt == mutedAt; ++i) {
        auto const at = bounded.Now;
        if (bounded.Step(rendering).Action == AudioStreamAction::Unmute) unmutedAt = at;
    }
    Check(unmutedAt - mutedAt == AudioStreamRecoveryPolicy::MuteHold,
          "a session that never stops must be unmuted after MuteHold");
}

void TestUnknownStreamingStateIsNotAStall() {
    Harness h;
    h.SkipConnectKick();
    AudioStreamSample const unknown{.EndpointFound = true, .SessionFound = true};
    for (int i = 0; i < 20; ++i) {
        Check(h.Step(unknown).Action == AudioStreamAction::None, "an unreported jack state must not cause kicks");
    }
}

void TestHealthFollowsTheSilenceRecovery() {
    using apc::audio::AudioStreamHealth;
    Harness h;
    Check(h.Step(c_paused).Action == AudioStreamAction::None, "a new session must settle first");
    Check(h.Step(c_paused).Action == AudioStreamAction::Mute, "the connect kick must start");
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
          "the routine connect kick must not be shown as a restart");
    h.FinishKick(c_paused);
    Check(h.Step(c_paused).Action == AudioStreamAction::None, "the settled connect kick must end");

    bool sawRestarting = false;
    bool restartingUntilExhausted = true;
    bool exhausted = false;
    for (int i = 0; i < 400 && !exhausted; ++i) {
        auto const decision = h.Step(c_stalled);
        auto const health = AudioStreamRecoveryPolicy::Health(h.State);
        exhausted = decision.Event == AudioStreamEvent::Exhausted;
        if (health == AudioStreamHealth::AwaitingAudio) sawRestarting = true;
        if (!exhausted && health != AudioStreamHealth::AwaitingAudio) restartingUntilExhausted = false;
    }
    Check(sawRestarting, "a silent stream must be shown as waiting for audio");
    Check(restartingUntilExhausted, "a silent stream must wait for audio from its start through every restart");
    Check(exhausted && AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Silent,
          "a stream that stayed silent after every restart must be shown as silent");

    Check(h.Step(c_paused).Action == AudioStreamAction::None, "a suspended source must not be kicked");
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
          "the end of the streaming episode must clear the silent state");
}

void TestAudibleAudioClearsTheSilentState() {
    using apc::audio::AudioStreamHealth;
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    for (int i = 0; i < 400 && AudioStreamRecoveryPolicy::Health(h.State) != AudioStreamHealth::Silent; ++i) {
        static_cast<void>(h.Step(c_stalled));
    }
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Silent, "the budget must be exhausted");
    Check(h.Step(c_playing).Action == AudioStreamAction::None, "audible audio must not be kicked");
    Check(AudioStreamRecoveryPolicy::Health(h.State) == AudioStreamHealth::Normal,
          "audible audio must clear the silent state");
}

} // namespace

int RunAudioStreamRecoveryPolicyTests() {
    TestConnectKickWaitsForTheSession();
    TestAudibleAudioSkipsTheConnectKick();
    TestUserMutedSessionIsNeverTouched();
    TestStalledStreamIsKickedAndRecovers();
    TestSilenceAfterAudioInTheSameEpisodeIsContent();
    TestRecoveryIsNotReportedAcrossEpisodes();
    TestLostSessionCannotRecoverInTheNextEpisode();
    TestDigitalSilenceExhaustsTheBudget();
    TestManualRequest();
    TestLostSessionEndsTheMuteHoldImmediately();
    TestMuteEndsOnceTheSessionStops();
    TestUnknownStreamingStateIsNotAStall();
    TestHealthFollowsTheSilenceRecovery();
    TestAudibleAudioClearsTheSilentState();
    TestOnlyAStreamWithoutAudioWaitsForIt();
    TestEveryStreamIsTraced();
    TestAStreamStartingWithTheConnectionIsConfirmedQuickly();
    if (g_failures.load() == 0) std::cout << "AudioStreamRecoveryPolicy tests passed\n";
    return g_failures.load();
}
