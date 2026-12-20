#include <core/AudioStreamWatchdog.hpp>
#include <util/RuntimeApartment.hpp>

#include <windows.h>
#include <wil/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace apc::audio {
namespace {

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Native Timer //////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

// The timer handle owns this context. An admitted callback retains it before disassociating, so the context
// and its timer may be released from the callback's own thread. The watchdog drains wakes with its own
// Running flag instead of waiting on the threadpool.
struct NativeTimerContext : std::enable_shared_from_this<NativeTimerContext> {
    util::LogSink Log;
    AudioStreamWatchdogDependencies::Wake Deliver;
    wil::unique_threadpool_timer Timer;

    static void CALLBACK OnTimer(PTP_CALLBACK_INSTANCE instance, void* context, PTP_TIMER) noexcept {
        auto lifetime = static_cast<NativeTimerContext*>(context)->shared_from_this();
        DisassociateCurrentThreadFromCallback(instance);
        util::RuntimeApartment apartment;
        if (!apartment.Ready()) {
            lifetime->Log.Write(L"[AudioStreamWatchdog] warning: wake skipped, apartment unavailable");
            return;
        }
        try {
            if (lifetime->Deliver) lifetime->Deliver();
        } catch (...) {
            lifetime->Log.UnknownException(L"[AudioStreamWatchdog] wake failed");
        }
    }
};

class NativeTimer final : public AudioStreamTimer {
public:
    explicit NativeTimer(std::shared_ptr<NativeTimerContext> context) : m_context(std::move(context)) {}

    ~NativeTimer() override { SetThreadpoolTimer(m_context->Timer.get(), nullptr, 0, 0); }

    void Arm(std::chrono::milliseconds delay) noexcept override {
        LARGE_INTEGER relative{};
        relative.QuadPart = -std::max<long long>(delay.count(), 0) * 10'000LL;
        FILETIME dueTime{relative.LowPart, static_cast<DWORD>(relative.HighPart)};
        SetThreadpoolTimer(m_context->Timer.get(), &dueTime, 0, 0);
    }

private:
    std::shared_ptr<NativeTimerContext> m_context;
};

std::unique_ptr<AudioStreamTimer> CreateNativeTimer(AudioStreamWatchdogDependencies::Wake wake, util::LogSink log) {
    auto context = std::make_shared<NativeTimerContext>();
    context->Log = std::move(log);
    context->Deliver = std::move(wake);
    context->Timer.reset(CreateThreadpoolTimer(NativeTimerContext::OnTimer, context.get(), nullptr));
    if (!context->Timer) return {};
    return std::make_unique<NativeTimer>(std::move(context));
}

[[nodiscard]] std::wstring_view ReasonName(AudioStreamKickReason reason) noexcept {
    switch (reason) {
        case AudioStreamKickReason::Connected: return L"connected";
        case AudioStreamKickReason::Silence: return L"silence";
        case AudioStreamKickReason::Manual: return L"manual";
        case AudioStreamKickReason::None: break;
    }
    return L"none";
}

[[nodiscard]] int Severity(AudioStreamHealth health) noexcept {
    switch (health) {
        case AudioStreamHealth::AwaitingAudio: return 2;
        case AudioStreamHealth::Silent: return 1;
        case AudioStreamHealth::Normal: break;
    }
    return 0;
}

[[nodiscard]] std::vector<std::wstring> Normalize(std::vector<std::wstring> ids) {
    std::erase_if(ids, [](std::wstring const& id) { return id.empty(); });
    std::ranges::sort(ids);
    auto const duplicates = std::ranges::unique(ids);
    ids.erase(duplicates.begin(), duplicates.end());
    return ids;
}

} // namespace

/*------------------------------------------------------------------------------------------------------------*/
/*//////// State /////////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

struct AudioStreamWatchdog::State : std::enable_shared_from_this<AudioStreamWatchdog::State> {
    // A brief discovery gap can overlap the first 20 ms probe. Retry on the existing timer, never in a wait loop.
    static constexpr std::chrono::milliseconds RestoreInterval{100};
    static constexpr std::size_t MaxRestoreRetries = 10;

    struct OwnedMute {
        std::chrono::steady_clock::time_point Since;
        std::optional<std::chrono::steady_clock::time_point> RetryAt;
        std::size_t Retries = 0;
    };

    struct Entry {
        std::wstring Id;
        std::wstring EndpointTag;
        // Pinned from the mute until its restoration, even if the device acquires a different session.
        AudioStreamSession Session;
        AudioStreamRecoveryState Recovery;
        std::optional<OwnedMute> Mute;
    };

    util::LogSink Log;
    std::unique_ptr<AudioStreamPlatform> Platform;
    std::function<std::chrono::steady_clock::time_point()> Now;
    std::unique_ptr<AudioStreamTimer> Timer;
    std::function<void()> HealthChanged;
    std::atomic<AudioStreamHealth> Health{AudioStreamHealth::Normal};

    // Protects only the inbox and admission flags below. Platform calls, logging and timer arming run unlocked.
    std::mutex Mutex;
    std::condition_variable Idle;
    std::vector<std::wstring> Desired;
    std::vector<std::wstring> Manual;
    bool Running = false;
    bool Rerun = false;
    bool Paused = false;
    bool Stopped = false;

    // Owned by the single admitted wake; by Drain once that wake has finished and no new one can start.
    std::vector<Entry> Entries;

    void Arm(std::chrono::milliseconds delay) const noexcept {
        if (Timer) Timer->Arm(delay);
    }

    void PublishHealth(AudioStreamHealth health) noexcept {
        if (Health.exchange(health) == health || !HealthChanged) return;
        try {
            HealthChanged();
        } catch (...) {
        }
    }

    // An entry being retired has no next wake. Always make one final attempt, even before a pending retry is due.
    void Release(Entry& entry, bool finalAttempt) noexcept {
        if (!entry.Mute) return;
        auto& mute = *entry.Mute;
        bool restored = false;
        try {
            restored = Platform->SetSessionMute(entry.Session, false);
        } catch (...) {
        }
        if (!restored && !finalAttempt) {
            if (mute.Retries < MaxRestoreRetries) {
                ++mute.Retries;
                mute.RetryAt = Now() + RestoreInterval;
            } else {
                // Keep ownership but stop probing. The next successful observation or retirement gets one last try.
                mute.RetryAt.reset();
                Log.Write(L"[AudioStreamWatchdog] warning: session unmute deferred until session discovery resumes");
            }
            return;
        }
        try {
            const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(Now() - mute.Since);
            Log.Write(std::format(L"[AudioStreamWatchdog] {} after {} ms endpoint={} retries={}",
                                  restored ? L"session unmuted" : L"warning: session unmute failed",
                                  held.count(),
                                  entry.EndpointTag,
                                  mute.Retries));
        } catch (...) {
        }
        entry.Mute.reset();
    }

    // Every streaming episode leaves its start, its first audio and its end in the log, so a silent stream can be
    // told apart from a paused source afterwards.
    void ReportAudioArrived(Entry const& entry, AudioStreamDecision const& decision) const {
        auto const sinceStart = decision.AudioArrived->count();
        if (decision.Event == AudioStreamEvent::Recovered) {
            Log.Write(
                std::format(L"[AudioStreamWatchdog] audio present {} ms after stream start, {} ms after restart {} "
                            L"endpoint={}",
                            sinceStart,
                            decision.SinceRestart.count(),
                            decision.RestartsBeforeAudio,
                            entry.EndpointTag));
        } else if (decision.RestartsBeforeAudio != 0) {
            Log.Write(std::format(L"[AudioStreamWatchdog] audio present {} ms after stream start, after {} restarts "
                                  L"endpoint={}",
                                  sinceStart,
                                  decision.RestartsBeforeAudio,
                                  entry.EndpointTag));
        } else {
            Log.Write(std::format(L"[AudioStreamWatchdog] audio present {} ms after stream start endpoint={}",
                                  sinceStart,
                                  entry.EndpointTag));
        }
    }

    void Report(Entry const& entry, AudioStreamDecision const& decision) const noexcept {
        auto const event = decision.Event;
        try {
            if (decision.StreamStarted) {
                Log.Write(std::format(L"[AudioStreamWatchdog] stream started endpoint={}", entry.EndpointTag));
            }
            if (decision.AudioArrived) ReportAudioArrived(entry, decision);
            switch (event) {
                case AudioStreamEvent::KickStarted:
                    Log.Write(std::format(L"[AudioStreamWatchdog] restarting capture endpoint={} reason={} attempt={}",
                                          entry.EndpointTag,
                                          ReasonName(entry.Recovery.LastKickReason),
                                          entry.Recovery.SilenceKicks));
                    break;
                case AudioStreamEvent::Recovered:
                    // The first audio of the episode carries the restart; ReportAudioArrived wrote it.
                    if (decision.AudioArrived) break;
                    Log.Write(std::format(L"[AudioStreamWatchdog] audio present {} ms after restart endpoint={}",
                                          decision.SinceRestart.count(),
                                          entry.EndpointTag));
                    break;
                case AudioStreamEvent::Exhausted:
                    Log.Write(std::format(L"[AudioStreamWatchdog] warning: still silent after {} restarts endpoint={}",
                                          AudioStreamRecoveryPolicy::MaxSilenceKicks,
                                          entry.EndpointTag));
                    break;
                case AudioStreamEvent::ManualSkippedMuted:
                    Log.Write(std::format(L"[AudioStreamWatchdog] manual restart skipped, session is muted endpoint={}",
                                          entry.EndpointTag));
                    break;
                case AudioStreamEvent::ManualSkippedNoSession:
                    Log.Write(L"[AudioStreamWatchdog] manual restart skipped, no audio session found");
                    break;
                case AudioStreamEvent::None: break;
            }
            if (decision.StreamEnded) {
                Log.Write(std::format(L"[AudioStreamWatchdog] stream ended after {} ms audible={} endpoint={}",
                                      decision.StreamEnded->count(),
                                      decision.StreamEndedAudible,
                                      entry.EndpointTag));
            }
        } catch (...) {
        }
    }

    [[nodiscard]] std::chrono::milliseconds Advance(Entry& entry, bool manualRequest) noexcept {
        // Do not feed our own mute to the user-mute branch or advance the settle clock while restoration is pending.
        if (entry.Mute && entry.Mute->RetryAt) {
            const auto remaining = *entry.Mute->RetryAt - Now();
            if (remaining > std::chrono::steady_clock::duration::zero())
                return std::chrono::ceil<std::chrono::milliseconds>(remaining);
            Release(entry, false);
            if (entry.Mute) return entry.Mute->RetryAt ? RestoreInterval : AudioStreamRecoveryPolicy::SampleInterval;
            entry.Recovery.PhaseSince = entry.Recovery.LastKickEndedAt = Now();
            return AudioStreamRecoveryPolicy::UnmuteSettle;
        }

        AudioStreamObservation observation;
        try {
            observation = Platform->Observe(entry.Id);
        } catch (...) {
            observation = {};
        }
        auto const now = Now();
        if (observation.Sample.SessionFound) {
            const bool replaced =
                !entry.Session.InstanceId.empty() && entry.Session.InstanceId != observation.Session.InstanceId;
            if (entry.Mute && entry.Mute->Retries != 0) {
                // Fast retries ran out. This is the first available session since then.
                if (replaced || observation.Sample.SessionMuted)
                    Release(entry, true);
                else
                    entry.Mute.reset();
                if (!replaced) {
                    entry.Recovery.PhaseSince = entry.Recovery.LastKickEndedAt = Now();
                    return AudioStreamRecoveryPolicy::UnmuteSettle;
                }
            }
            if (!entry.Mute) {
                if (replaced) {
                    // A replacement may arrive between samples with no intervening "missing" observation.
                    Report(entry, AudioStreamRecoveryPolicy::EndEpisode(entry.Recovery, now));
                    entry.Recovery = {.ConnectKickPending = false};
                }
                entry.Session = std::move(observation.Session);
                entry.EndpointTag = std::move(observation.EndpointTag);
            }
        }
        auto decision = AudioStreamRecoveryPolicy::Step(entry.Recovery, observation.Sample, now, manualRequest);
        if (decision.Action == AudioStreamAction::Mute) {
            // Ownership is recorded before the call so that every exit path restores the session.
            entry.Mute.emplace(OwnedMute{.Since = now});
            auto muted = false;
            try {
                muted = Platform->SetSessionMute(entry.Session, true);
            } catch (...) {
            }
            if (!muted) {
                Release(entry, true);
                entry.Recovery.Phase = AudioStreamPhase::Observing;
                decision.Event = AudioStreamEvent::None;
                decision.NextWake = AudioStreamRecoveryPolicy::SampleInterval;
                Log.Write(std::format(L"[AudioStreamWatchdog] warning: session could not be muted endpoint={}",
                                      entry.EndpointTag));
            }
        } else if (decision.Action == AudioStreamAction::Unmute) {
            Release(entry, false);
            if (entry.Mute) decision.NextWake = RestoreInterval;
        }
        Report(entry, decision);
        return decision.NextWake;
    }

    // Removal can win the race with a final platform sample. Close the episode even during a restart.
    void Retire(Entry& entry) noexcept {
        Release(entry, true);
        if (entry.Recovery.WasStreaming) Report(entry, AudioStreamRecoveryPolicy::EndEpisode(entry.Recovery, Now()));
    }

    // Owned by the admitted wake. Restores every session this watchdog muted and forgets the devices.
    void ReleaseEntries() noexcept {
        for (auto& entry : Entries)
            Retire(entry);
        Entries.clear();
        PublishHealth(AudioStreamHealth::Normal);
    }

    void OnWake() noexcept {
        std::vector<std::wstring> desired;
        std::vector<std::wstring> manual;
        bool paused = false;
        {
            std::scoped_lock lock(Mutex);
            if (Stopped) return;
            if (Running) {
                Rerun = true;
                return;
            }
            Running = true;
            paused = Paused;
            if (!paused) {
                desired = Desired;
                manual = std::exchange(Manual, {});
            }
        }

        std::optional<std::chrono::milliseconds> nextWake;
        if (!paused) Observe(desired, manual, nextWake);

        // A pause that is pending now is completed by this wake, which still owns Entries; Quiesce never waits.
        bool rerun = false;
        bool halted = false;
        for (;;) {
            bool releaseForPause = false;
            {
                std::scoped_lock lock(Mutex);
                if (Paused && !Stopped && !Entries.empty()) {
                    releaseForPause = true;
                } else {
                    Running = false;
                    rerun = std::exchange(Rerun, false);
                    halted = Stopped || Paused;
                }
            }
            if (!releaseForPause) break;
            ReleaseEntries();
        }
        Idle.notify_all();
        if (halted) return;
        if (rerun) {
            Arm(std::chrono::milliseconds::zero());
        } else if (nextWake) {
            Arm(*nextWake);
        }
    }

    void Observe(std::vector<std::wstring> const& desired,
                 std::vector<std::wstring> const& manual,
                 std::optional<std::chrono::milliseconds>& nextWake) noexcept {
        auto health = AudioStreamHealth::Normal;
        try {
            for (auto& entry : Entries) {
                if (!std::ranges::binary_search(desired, entry.Id)) Retire(entry);
            }
            std::erase_if(Entries, [&](Entry const& entry) { return !std::ranges::binary_search(desired, entry.Id); });
            for (auto const& id : desired) {
                if (std::ranges::find(Entries, id, &Entry::Id) != Entries.end()) continue;
                Entry entry{.Id = id};
                entry.Recovery.PhaseSince = Now();
                Entries.push_back(std::move(entry));
            }
            for (auto& entry : Entries) {
                auto const wake = Advance(entry, std::ranges::find(manual, entry.Id) != manual.end());
                nextWake = nextWake ? std::min(*nextWake, wake) : wake;
                auto const entryHealth = AudioStreamRecoveryPolicy::Health(entry.Recovery);
                if (Severity(entryHealth) > Severity(health)) health = entryHealth;
            }
        } catch (...) {
            Log.UnknownException(L"[AudioStreamWatchdog] wake failed");
            nextWake = AudioStreamRecoveryPolicy::SampleInterval;
        }
        PublishHealth(health);
    }

    void Pause() noexcept {
        {
            std::scoped_lock lock(Mutex);
            if (Stopped || Paused) return;
            Paused = true;
            Manual.clear();
        }
        // The running wake releases the sessions when it finishes; otherwise this armed one does.
        Arm(std::chrono::milliseconds::zero());
    }

    void Drain() noexcept {
        {
            std::unique_lock lock(Mutex);
            if (Stopped) return;
            Stopped = true;
            Desired.clear();
            Manual.clear();
            Idle.wait(lock, [this] { return !Running; });
        }
        for (auto& entry : Entries)
            Retire(entry);
        Entries.clear();
        Health.store(AudioStreamHealth::Normal);
    }
};

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Constructors //////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

AudioStreamWatchdog::AudioStreamWatchdog(AudioStreamWatchdogDependencies dependencies)
    : m_state(std::make_shared<State>()) {
    m_state->Log = dependencies.Log;
    m_state->HealthChanged = std::move(dependencies.HealthChanged);
    m_state->Platform = dependencies.Platform ? std::move(dependencies.Platform) : CreateWindowsAudioStreamPlatform();
    m_state->Now = dependencies.Now ? std::move(dependencies.Now) : [] { return std::chrono::steady_clock::now(); };
    AudioStreamWatchdogDependencies::Wake wake = [weak = std::weak_ptr(m_state)] {
        if (auto state = weak.lock()) state->OnWake();
    };
    m_state->Timer = dependencies.CreateTimer ? dependencies.CreateTimer(std::move(wake))
                                              : CreateNativeTimer(std::move(wake), dependencies.Log);
    if (!m_state->Timer) m_state->Log.Write(L"[AudioStreamWatchdog] warning: timer unavailable, watchdog disabled");
}

AudioStreamWatchdog::~AudioStreamWatchdog() {
    Stop();
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void AudioStreamWatchdog::Reconcile(std::vector<std::wstring> connectedDeviceIds) {
    auto desired = Normalize(std::move(connectedDeviceIds));
    {
        std::scoped_lock lock(m_state->Mutex);
        if (m_state->Stopped || m_state->Desired == desired) return;
        m_state->Desired = std::move(desired);
        if (m_state->Paused) return;
    }
    m_state->Arm(std::chrono::milliseconds::zero());
}

std::size_t AudioStreamWatchdog::RequestKick(std::vector<std::wstring> const& deviceIds) {
    std::size_t admitted = 0;
    {
        std::scoped_lock lock(m_state->Mutex);
        if (m_state->Stopped || m_state->Paused) return 0;
        for (auto const& id : deviceIds) {
            if (!std::ranges::binary_search(m_state->Desired, id)) continue;
            if (std::ranges::find(m_state->Manual, id) == m_state->Manual.end()) m_state->Manual.push_back(id);
            ++admitted;
        }
    }
    if (admitted != 0) m_state->Arm(std::chrono::milliseconds::zero());
    return admitted;
}

void AudioStreamWatchdog::Quiesce() noexcept {
    m_state->Pause();
}

void AudioStreamWatchdog::Resume() noexcept {
    {
        std::scoped_lock lock(m_state->Mutex);
        if (m_state->Stopped || !std::exchange(m_state->Paused, false)) return;
        if (m_state->Desired.empty()) return;
    }
    m_state->Arm(std::chrono::milliseconds::zero());
}

void AudioStreamWatchdog::Stop() noexcept {
    m_state->Drain();
}

AudioStreamHealth AudioStreamWatchdog::Health() const noexcept {
    return m_state->Health.load();
}

} // namespace apc::audio
