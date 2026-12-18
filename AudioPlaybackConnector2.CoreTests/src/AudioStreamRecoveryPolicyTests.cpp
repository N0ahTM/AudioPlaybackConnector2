#include "TestCheck.hpp"

#include <core/AudioStreamRecoveryPolicy.hpp>

#include <chrono>
#include <iostream>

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
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "after the user unmutes, detection starts from zero");
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "two silent samples after the unmute are not a stall");
    Check(h.Step(c_stalled).Action == AudioStreamAction::Mute, "a stall after the user unmutes must be kicked");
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
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "one silent sample is not a stall");
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "two silent samples are not a stall");
    auto const kick = h.Step(c_stalled);
    Check(kick.Action == AudioStreamAction::Mute, "three silent streaming samples must start a kick");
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
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "one silent sample is not a stall");
    Check(h.Step(c_stalled).Action == AudioStreamAction::None, "two silent samples are not a stall");
    Check(h.Step(c_stalled).Action == AudioStreamAction::Mute, "a new episode without any audio must be kicked");
}

void TestRecoveryIsNotReportedAcrossEpisodes() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    for (int i = 0; i < 3; ++i)
        (void)h.Step(c_stalled);
    Check(h.State.Phase == AudioStreamPhase::KickMuted, "the stalled episode must have been kicked");
    h.FinishKick(c_stalled);
    Check(h.Step(c_paused).Event == AudioStreamEvent::None, "a source that suspends after a kick is not a recovery");
    for (int i = 0; i < 5; ++i)
        (void)h.Step(c_paused);
    Check(h.Step(c_playing).Event == AudioStreamEvent::None,
          "audio in a later episode must not be attributed to an earlier restart");
}

void TestDigitalSilenceExhaustsTheBudget() {
    Harness h;
    h.SkipConnectKick();
    EndEpisode(h);
    std::size_t kicks = 0;
    std::size_t exhausted = 0;
    AudioStreamRecoveryState::TimePoint lastKickAt{};
    for (int i = 0; i < 400; ++i) {
        auto const before = h.Now;
        auto const decision = h.Step(c_stalled);
        if (decision.Action == AudioStreamAction::Mute) {
            if (kicks == 1) Check(before - lastKickAt >= 3s, "the second kick must respect the first gap");
            if (kicks == 2) Check(before - lastKickAt >= 10s, "the third kick must respect the second gap");
            lastKickAt = before;
            ++kicks;
        }
        if (decision.Event == AudioStreamEvent::Exhausted) ++exhausted;
    }
    Check(kicks == AudioStreamRecoveryPolicy::MaxSilenceKicks,
          "a stream of digital silence must cost a bounded budget");
    Check(exhausted == 1, "exhaustion must be reported exactly once per episode");
    Check(h.State.Phase == AudioStreamPhase::Observing, "an exhausted device must keep being observed");

    // A new streaming episode re-arms the budget.
    for (int i = 0; i < 3; ++i) {
        Check(h.Step(c_paused).Action == AudioStreamAction::None, "a paused source must not be kicked");
    }
    kicks = 0;
    for (int i = 0; i < 10 && kicks == 0; ++i) {
        if (h.Step(c_stalled).Action == AudioStreamAction::Mute) ++kicks;
    }
    Check(kicks == 1, "a new streaming episode must be allowed to kick again");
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
        if (health == AudioStreamHealth::Restarting) sawRestarting = true;
        if (sawRestarting && !exhausted && health != AudioStreamHealth::Restarting) restartingUntilExhausted = false;
    }
    Check(sawRestarting, "a silence restart must be shown as restarting");
    Check(restartingUntilExhausted, "the gaps between silence restarts must stay restarting");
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
    TestDigitalSilenceExhaustsTheBudget();
    TestManualRequest();
    TestLostSessionEndsTheMuteHoldImmediately();
    TestMuteEndsOnceTheSessionStops();
    TestUnknownStreamingStateIsNotAStall();
    TestHealthFollowsTheSilenceRecovery();
    TestAudibleAudioClearsTheSilentState();
    if (g_failures.load() == 0) std::cout << "AudioStreamRecoveryPolicy tests passed\n";
    return g_failures.load();
}
