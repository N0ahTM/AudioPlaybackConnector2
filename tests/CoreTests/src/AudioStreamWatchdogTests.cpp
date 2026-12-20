#include "TestCheck.hpp"

#include <core/AudioStreamWatchdog.hpp>
#include <util/Logger.hpp>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using apc::audio::AudioStreamObservation;
using apc::audio::AudioStreamRecoveryPolicy;
using apc::audio::AudioStreamSample;
using apc::audio::AudioStreamWatchdog;

constexpr AudioStreamSample c_paused{.EndpointFound = true, .SessionFound = true, .IsStreaming = false};
constexpr AudioStreamSample c_playing{.EndpointFound = true, .SessionFound = true, .IsStreaming = true, .Peak = 0.05F};
constexpr AudioStreamSample c_userMuted{
    .EndpointFound = true, .SessionFound = true, .SessionMuted = true, .IsStreaming = true};
constexpr AudioStreamSample c_stalled{.EndpointFound = true, .SessionFound = true, .IsStreaming = true};

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Fakes /////////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

struct FakeWorld {
    std::mutex Mutex;
    std::map<std::wstring, AudioStreamSample> Samples;
    std::map<std::wstring, bool> Muted;
    std::vector<std::pair<std::wstring, bool>> MuteCalls;
    std::size_t Observations = 0;
    bool ThrowOnObserve = false;
    bool FailMute = false;
    std::wstring InstanceId = L"original";
    std::chrono::steady_clock::time_point UnavailableUntil{};
    // Like the audio service, stop a session's stream while it is muted. Without it the state stays unknown.
    bool StopsMutedSessions = true;
    // Owned by the world so that no address of a test local outlives its scope.
    std::shared_ptr<std::binary_semaphore> EnteredObserve;
    std::shared_ptr<std::binary_semaphore> ReleaseObserve;

    std::function<void()> Wake;
    std::optional<std::chrono::milliseconds> Armed;
    std::size_t ArmCount = 0;
    std::chrono::steady_clock::time_point Now{};

    [[nodiscard]] bool IsMuted(std::wstring const& id) {
        std::scoped_lock lock(Mutex);
        return Muted[id];
    }

    [[nodiscard]] std::size_t MuteCallCount() {
        std::scoped_lock lock(Mutex);
        return MuteCalls.size();
    }

    // Delivers the armed wake after advancing the clock by its delay. Returns false when nothing is armed.
    bool Fire() {
        std::function<void()> wake;
        {
            std::scoped_lock lock(Mutex);
            if (!Armed) return false;
            Now += *Armed;
            Armed.reset();
            wake = Wake;
        }
        wake();
        return true;
    }

    void FireUntilIdle(std::size_t limit = 64) {
        for (std::size_t i = 0; i < limit && Fire(); ++i) {
        }
    }
};

class FakePlatform final : public apc::audio::AudioStreamPlatform {
public:
    explicit FakePlatform(std::shared_ptr<FakeWorld> world) : m_world(std::move(world)) {}

    [[nodiscard]] AudioStreamObservation Observe(std::wstring const& deviceId) override {
        std::shared_ptr<std::binary_semaphore> entered;
        std::shared_ptr<std::binary_semaphore> release;
        AudioStreamObservation observation;
        {
            std::scoped_lock lock(m_world->Mutex);
            ++m_world->Observations;
            if (m_world->ThrowOnObserve) throw std::runtime_error("observe failed");
            if (m_world->Now < m_world->UnavailableUntil) return {};
            observation.Sample = m_world->Samples[deviceId];
            if (observation.Sample.SessionFound) {
                observation.Session = {deviceId, m_world->InstanceId};
                observation.Sample.SessionMuted = observation.Sample.SessionMuted || m_world->Muted[deviceId];
                if (m_world->StopsMutedSessions && !observation.Sample.SessionActive) {
                    observation.Sample.SessionActive = !observation.Sample.SessionMuted;
                }
            }
            observation.EndpointTag = L"{tag}";
            entered = m_world->EnteredObserve;
            release = m_world->ReleaseObserve;
        }
        if (entered) entered->release();
        if (release) release->acquire();
        return observation;
    }

    [[nodiscard]] bool SetSessionMute(apc::audio::AudioStreamSession const& session, bool muted) override {
        std::scoped_lock lock(m_world->Mutex);
        const auto& deviceId = session.RenderEndpointId;
        if (session.InstanceId != m_world->InstanceId) return false;
        m_world->MuteCalls.emplace_back(deviceId, muted);
        if (m_world->Now < m_world->UnavailableUntil || (muted && m_world->FailMute)) return false;
        m_world->Muted[deviceId] = muted;
        return true;
    }

private:
    std::shared_ptr<FakeWorld> m_world;
};

class FakeTimer final : public apc::audio::AudioStreamTimer {
public:
    explicit FakeTimer(std::shared_ptr<FakeWorld> world) : m_world(std::move(world)) {}

    void Arm(std::chrono::milliseconds delay) noexcept override {
        std::scoped_lock lock(m_world->Mutex);
        m_world->Armed = delay;
        ++m_world->ArmCount;
    }

private:
    std::shared_ptr<FakeWorld> m_world;
};

struct Fixture {
    std::shared_ptr<FakeWorld> World = std::make_shared<FakeWorld>();
    std::unique_ptr<AudioStreamWatchdog> Watchdog;

    explicit Fixture(std::function<void()> healthChanged = {}, util::LogSink log = {}) {
        apc::audio::AudioStreamWatchdogDependencies dependencies;
        dependencies.Log = std::move(log);
        dependencies.HealthChanged = std::move(healthChanged);
        dependencies.Platform = std::make_unique<FakePlatform>(World);
        dependencies.CreateTimer = [world = World](apc::audio::AudioStreamWatchdogDependencies::Wake wake) {
            {
                std::scoped_lock lock(world->Mutex);
                world->Wake = std::move(wake);
            }
            return std::make_unique<FakeTimer>(world);
        };
        dependencies.Now = [world = World] {
            std::scoped_lock lock(world->Mutex);
            return world->Now;
        };
        Watchdog = std::make_unique<AudioStreamWatchdog>(std::move(dependencies));
    }

    void SetSample(std::wstring const& id, AudioStreamSample sample) {
        std::scoped_lock lock(World->Mutex);
        World->Samples[id] = sample;
    }

    // Advances until the device's session is muted by the watchdog.
    void DriveUntilMuted(std::wstring const& id) {
        for (int i = 0; i < 16 && !World->IsMuted(id); ++i) {
            if (!World->Fire()) break;
        }
        Check(World->IsMuted(id), "the watchdog must have muted the session");
    }
};

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Tests /////////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TestReconcileIsIdempotentAndNeverCallsThePlatform() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    f.Watchdog->Reconcile({L"a"});
    Check(f.World->ArmCount == 1, "a new device must arm the timer");
    Check(f.World->Observations == 0, "reconcile must not call the platform");
    f.Watchdog->Reconcile({L"a", L"a", L""});
    Check(f.World->ArmCount == 1, "an unchanged device set must not re-arm the timer");
    f.World->FireUntilIdle(4);
    Check(f.World->Observations > 0, "the wake must observe the device");
    Check(f.World->MuteCallCount() == 0, "audible audio must never be muted");
}

void TestConnectKickMutesAndUnmutesOnce() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.World->FireUntilIdle(8);
    Check(!f.World->IsMuted(L"a"), "the session must be unmuted again");
    Check(f.World->MuteCallCount() == 2, "a paused source must get exactly one mute and one unmute");
}

// Records the clock of every mute call, so a test can measure how long the session stayed muted.
std::chrono::milliseconds MutedFor(FakeWorld& world, std::function<void()> const& drive) {
    auto const before = world.MuteCallCount();
    std::optional<std::chrono::steady_clock::time_point> mutedAt;
    std::optional<std::chrono::steady_clock::time_point> unmutedAt;
    for (int i = 0; i < 128 && !unmutedAt; ++i) {
        drive();
        std::scoped_lock lock(world.Mutex);
        for (auto index = before; index < world.MuteCalls.size(); ++index) {
            if (world.MuteCalls[index].second && !mutedAt) mutedAt = world.Now;
            if (!world.MuteCalls[index].second && mutedAt && !unmutedAt) unmutedAt = world.Now;
        }
    }
    Check(mutedAt && unmutedAt, "the session must have been muted and unmuted");
    return mutedAt && unmutedAt ? std::chrono::duration_cast<std::chrono::milliseconds>(*unmutedAt - *mutedAt) : 0ms;
}

void TestUnmuteFollowsTheStoppedSession() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    f.Watchdog->Reconcile({L"a"});
    f.World->Fire();
    Check(f.Watchdog->RequestKick({L"a"}) == 1, "the watched device must admit a manual request");
    auto const held = MutedFor(*f.World, [&] { f.World->Fire(); });
    Check(held == AudioStreamRecoveryPolicy::MuteProbeInterval,
          "the unmute must follow the first observation of the stopped session");
}

void TestMuteHoldBoundsASessionThatNeverStops() {
    Fixture f;
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->StopsMutedSessions = false;
    }
    f.SetSample(L"a", c_playing);
    f.Watchdog->Reconcile({L"a"});
    f.World->Fire();
    Check(f.Watchdog->RequestKick({L"a"}) == 1, "the watched device must admit a manual request");
    auto const held = MutedFor(*f.World, [&] { f.World->Fire(); });
    Check(held == AudioStreamRecoveryPolicy::MuteHold, "an unknown session state must keep the bounded mute hold");
}

void TestTransientSessionLossRetriesTheOwnedUnmute() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    f.Watchdog->Reconcile({L"a"});
    f.World->Fire();
    Check(f.Watchdog->RequestKick({L"a"}) == 1, "the manual restart must be admitted");
    f.DriveUntilMuted(L"a");
    f.World->UnavailableUntil = f.World->Now + 100ms;
    f.World->Fire();
    Check(f.World->IsMuted(L"a") && f.World->MuteCallCount() == 2, "the first unmute must encounter the gap");
    f.World->FireUntilIdle(16);
    Check(!f.World->IsMuted(L"a"), "a transient failure must not strand the session muted");
    Check(f.World->MuteCallCount() == 3, "the first successful retry must end the owned mute");
    f.Watchdog->Stop();
    Check(f.World->MuteCallCount() == 3, "stop must not unmute again after a successful retry");
}

void TestStopRetriesAnOutstandingUnmuteImmediately() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.World->UnavailableUntil = f.World->Now + 100ms;
    f.World->Fire();
    Check(f.World->IsMuted(L"a"), "a failed unmute must keep its owner until the next attempt");
    f.World->UnavailableUntil = f.World->Now;
    f.Watchdog->Stop();
    Check(!f.World->IsMuted(L"a"), "stop must retry immediately without waiting for the timer");
    const auto calls = f.World->MuteCallCount();
    f.World->Fire();
    Check(f.World->MuteCallCount() == calls, "a queued retry must not run after shutdown");
}

void TestRestoreRetriesAreBounded() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.World->UnavailableUntil = f.World->Now + 1h;
    f.World->FireUntilIdle(32);
    const auto calls = f.World->MuteCallCount();
    Check(calls > 2 && calls <= 12, "an unavailable session must get a bounded series of retries");
    f.World->FireUntilIdle(8);
    Check(f.World->MuteCallCount() == calls && f.World->Armed == AudioStreamRecoveryPolicy::SampleInterval,
          "an exhausted restore must return to the ordinary observation interval");
    f.World->UnavailableUntil = f.World->Now;
    f.World->Fire();
    Check(!f.World->IsMuted(L"a") && f.World->MuteCallCount() == calls + 1,
          "rediscovering the original muted session must restore it even after the fast retry window");
}

void TestReplacementWithoutAGapStartsANewEpisode() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    f.Watchdog->Reconcile({L"a"});
    f.World->Fire();
    f.World->InstanceId = L"replacement";
    f.SetSample(L"a", c_stalled);
    f.World->Fire();
    Check(f.Watchdog->Health() == apc::audio::AudioStreamHealth::AwaitingAudio,
          "a replacement session must not inherit the previous stream's audible state");
}

void TestReplacementSessionKeepsItsOwnMute() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.World->InstanceId = L"replacement";
    f.SetSample(L"a", c_userMuted);
    f.World->FireUntilIdle(32);
    f.Watchdog->Stop();
    Check(f.World->MuteCallCount() == 1 && f.World->IsMuted(L"a"),
          "restoring the original session must never unmute a replacement on the same endpoint");
}

void TestStopDuringTheMuteHoldRestoresTheSession() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.Watchdog->Stop();
    Check(!f.World->IsMuted(L"a"), "stop must restore a session the watchdog muted");
    auto const observations = f.World->Observations;
    auto const calls = f.World->MuteCallCount();
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->Armed = 0ms;
    }
    f.World->Fire();
    f.Watchdog->Reconcile({L"a", L"b"});
    Check(f.Watchdog->RequestKick({L"a"}) == 0, "a stopped watchdog must not admit requests");
    Check(f.World->Observations == observations && f.World->MuteCallCount() == calls,
          "a stopped watchdog must not touch the platform");
}

void TestQuiesceRestoresAndResumeObservesAgain() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    auto const calls = f.World->MuteCallCount();
    f.Watchdog->Quiesce();
    Check(f.World->MuteCallCount() == calls, "quiesce must not call the platform on the caller's thread");
    Check(f.World->Fire(), "quiesce must arm a wake that restores the sessions");
    Check(!f.World->IsMuted(L"a"), "the wake armed by quiesce must restore a session the watchdog muted");
    Check(!f.World->Fire(), "a quiesced watchdog must not re-arm the timer after restoring");
    auto const arms = f.World->ArmCount;
    f.Watchdog->Reconcile({L"a", L"b"});
    Check(f.World->ArmCount == arms, "a quiesced watchdog must not arm the timer");
    f.Watchdog->Resume();
    Check(f.World->ArmCount == arms + 1, "resume must arm the timer for the remembered devices");
    f.Watchdog->Resume();
    Check(f.World->ArmCount == arms + 1, "a second resume must be a no-op");
}

void TestDeviceLeavingDuringTheMuteHoldIsRestored() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.Watchdog->Reconcile({});
    f.World->Fire();
    Check(!f.World->IsMuted(L"a"), "a device that disconnects mid-kick must be unmuted");
    Check(!f.World->Fire(), "no device must leave the timer unarmed");
}

void TestDeviceRemovalClosesTheStreamInTheLog() {
    const auto path = std::filesystem::temp_directory_path() /
                      std::format(L"APC-stream-{}-{}.log", GetCurrentProcessId(), GetTickCount64());
    {
        util::Logger logger(path);
        Fixture f({}, logger.Sink());
        f.SetSample(L"a", c_playing);
        f.Watchdog->Reconcile({L"a"});
        f.World->Fire();
        f.World->Now += 1s;
        f.Watchdog->Reconcile({});
        f.World->Fire();
        f.Watchdog->Stop();
        Check(logger.Shutdown(5s), "the stream log must drain");
    }
    {
        std::ifstream file(path, std::ios::binary);
        const std::string log{std::istreambuf_iterator<char>{file}, {}};
        Check(log.contains("stream started endpoint={tag}"), "the watched stream must be logged");
        Check(log.contains("stream ended after 1000 ms audible=true endpoint={tag}") &&
                  log.find("stream ended") == log.rfind("stream ended"),
              "removing a playing device must log its duration and audibility exactly once");
    }
    std::filesystem::remove(path);
}

void TestPlatformFailuresAreContained() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->ThrowOnObserve = true;
    }
    f.Watchdog->Reconcile({L"a"});
    f.World->Fire();
    Check(f.World->Armed.has_value(), "a failing observation must keep the watchdog scheduled");
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->ThrowOnObserve = false;
        f.World->FailMute = true;
    }
    for (int i = 0; i < 6; ++i)
        f.World->Fire();
    Check(!f.World->IsMuted(L"a"), "a failed mute must not leave the session muted");
    {
        std::scoped_lock lock(f.World->Mutex);
        Check(!f.World->MuteCalls.empty() && !f.World->MuteCalls.back().second,
              "a failed mute must be followed by a restoring unmute");
    }
}

void TestUserMutedSessionIsNeverChanged() {
    Fixture f;
    f.SetSample(L"a", c_userMuted);
    f.Watchdog->Reconcile({L"a"});
    for (int i = 0; i < 12; ++i)
        f.World->Fire();
    Check(f.Watchdog->RequestKick({L"a"}) == 1, "a watched device must admit a manual request");
    for (int i = 0; i < 4; ++i)
        f.World->Fire();
    Check(f.World->MuteCallCount() == 0, "a user-muted session must never be changed");
}

void TestManualRequestAndMultipleDevices() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    f.SetSample(L"b", c_playing);
    f.Watchdog->Reconcile({L"b", L"a"});
    f.World->Fire();
    Check(f.Watchdog->RequestKick({L"a", L"unknown"}) == 1, "only watched devices may be requested");
    f.DriveUntilMuted(L"a");
    Check(!f.World->IsMuted(L"b"), "a request for one device must not mute another");
    f.World->FireUntilIdle(8);
    Check(!f.World->IsMuted(L"a"), "the requested device must be unmuted again");
    std::scoped_lock lock(f.World->Mutex);
    Check(f.World->MuteCalls.size() == 2, "a manual request must cause exactly one mute and one unmute");
}

void TestStopWaitsForTheRunningWake() {
    Fixture f;
    f.SetSample(L"a", c_playing);
    auto const entered = std::make_shared<std::binary_semaphore>(0);
    auto const release = std::make_shared<std::binary_semaphore>(0);
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->EnteredObserve = entered;
        f.World->ReleaseObserve = release;
    }
    f.Watchdog->Reconcile({L"a"});
    std::thread wake([&] { f.World->Fire(); });
    entered->acquire();
    std::atomic_bool stopped = false;
    std::thread stop([&] {
        f.Watchdog->Stop();
        stopped = true;
    });
    std::this_thread::sleep_for(50ms);
    Check(!stopped.load(), "stop must wait for the admitted wake");
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->EnteredObserve.reset();
        f.World->ReleaseObserve.reset();
    }
    release->release();
    wake.join();
    stop.join();
    Check(stopped.load(), "stop must return once the wake has finished");
    Check(!f.World->Armed.has_value(), "a wake that finishes during stop must not re-arm the timer");
}

void TestQuiesceDuringAWakeNeverWaits() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    auto const entered = std::make_shared<std::binary_semaphore>(0);
    auto const release = std::make_shared<std::binary_semaphore>(0);
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->EnteredObserve = entered;
        f.World->ReleaseObserve = release;
    }
    std::thread wake([&] { f.World->Fire(); });
    entered->acquire();
    f.Watchdog->Quiesce();
    Check(f.World->IsMuted(L"a"), "quiesce must return while the admitted wake still owns the session");
    f.World->Fire();
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->EnteredObserve.reset();
        f.World->ReleaseObserve.reset();
    }
    release->release();
    wake.join();
    Check(!f.World->IsMuted(L"a"), "the running wake must restore the session when it sees the pause");
    Check(!f.World->Fire(), "a paused watchdog must not keep its timer armed");
}

void TestDestructionRestoresTheSession() {
    Fixture f;
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.DriveUntilMuted(L"a");
    f.Watchdog.reset();
    Check(!f.World->IsMuted(L"a"), "destroying the watchdog must restore the session");
    {
        std::scoped_lock lock(f.World->Mutex);
        f.World->Armed = 0ms;
    }
    f.World->Fire();
}

void TestHealthIsPublishedForSilenceRestarts() {
    using apc::audio::AudioStreamHealth;
    std::atomic<int> changes{0};
    Fixture f([&changes] { changes.fetch_add(1); });
    f.SetSample(L"a", c_paused);
    f.Watchdog->Reconcile({L"a"});
    f.World->FireUntilIdle(16);
    Check(f.Watchdog->Health() == AudioStreamHealth::Normal && changes.load() == 0,
          "the routine connect kick must not publish a restart");

    f.SetSample(L"a", c_stalled);
    bool sawAwaiting = false;
    for (int i = 0; i < 400 && f.Watchdog->Health() != AudioStreamHealth::Silent && f.World->Fire(); ++i) {
        if (f.Watchdog->Health() == AudioStreamHealth::AwaitingAudio) sawAwaiting = true;
    }
    Check(sawAwaiting, "a stream without audio must be published as waiting for audio through its restarts");
    Check(f.Watchdog->Health() == AudioStreamHealth::Silent, "a stream that stays silent must be published as silent");
    Check(!f.World->IsMuted(L"a"), "the silent state must leave the session unmuted");
    auto const published = changes.load();
    Check(published == 2, "waiting for audio and silent must each be published once");

    f.SetSample(L"a", c_paused);
    f.World->Fire();
    Check(f.Watchdog->Health() == AudioStreamHealth::Normal && changes.load() == published + 1,
          "the end of the streaming episode must publish the normal state");
}

} // namespace

int RunAudioStreamWatchdogTests() {
    TestReconcileIsIdempotentAndNeverCallsThePlatform();
    TestConnectKickMutesAndUnmutesOnce();
    TestUnmuteFollowsTheStoppedSession();
    TestMuteHoldBoundsASessionThatNeverStops();
    TestTransientSessionLossRetriesTheOwnedUnmute();
    TestStopRetriesAnOutstandingUnmuteImmediately();
    TestRestoreRetriesAreBounded();
    TestReplacementWithoutAGapStartsANewEpisode();
    TestReplacementSessionKeepsItsOwnMute();
    TestStopDuringTheMuteHoldRestoresTheSession();
    TestQuiesceRestoresAndResumeObservesAgain();
    TestDeviceLeavingDuringTheMuteHoldIsRestored();
    TestDeviceRemovalClosesTheStreamInTheLog();
    TestPlatformFailuresAreContained();
    TestUserMutedSessionIsNeverChanged();
    TestManualRequestAndMultipleDevices();
    TestStopWaitsForTheRunningWake();
    TestQuiesceDuringAWakeNeverWaits();
    TestDestructionRestoresTheSession();
    TestHealthIsPublishedForSilenceRestarts();
    if (g_failures.load() == 0) std::cout << "AudioStreamWatchdog tests passed\n";
    return g_failures.load();
}
