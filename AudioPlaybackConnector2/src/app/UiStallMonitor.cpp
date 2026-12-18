#include <app/UiStallMonitor.hpp>

#include <windows.h>
#include <wil/resource.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <string>
#include <utility>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// State /////////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

struct UiStallMonitor::State {
    util::LogSink Log;
    PostPing Post;
    WriteDump Dump;
    std::chrono::milliseconds Threshold{};
    std::function<Clock::time_point()> Now;
    std::atomic<wchar_t const*> Step = nullptr;
    // Stop waits for its callbacks before the state can be released, so the callback context is this object.
    wil::unique_threadpool_timer Timer;

    // Protects only the ping record below. Posting, dumping and logging run unlocked.
    std::mutex Mutex;
    bool Stopped = false;
    bool PingOutstanding = false;
    Clock::time_point PingSentAt{};
    bool StallReported = false;
    bool DumpWritten = false;

    [[nodiscard]] Clock::time_point CurrentTime() const { return Now ? Now() : Clock::now(); }

    static void CALLBACK OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) noexcept {
        static_cast<State*>(context)->Tick();
    }

    void Tick() noexcept {
        try {
            auto const now = CurrentTime();
            bool post = false;
            std::optional<std::chrono::milliseconds> stalled;
            bool writeDump = false;
            {
                std::scoped_lock lock(Mutex);
                if (Stopped) return;
                if (!PingOutstanding) {
                    PingOutstanding = true;
                    PingSentAt = now;
                    post = true;
                } else if (!StallReported && now - PingSentAt >= Threshold) {
                    StallReported = true;
                    stalled = std::chrono::duration_cast<std::chrono::milliseconds>(now - PingSentAt);
                    writeDump = !std::exchange(DumpWritten, true);
                }
            }
            if (post) {
                bool posted = false;
                try {
                    posted = Post && Post();
                } catch (...) {
                }
                if (!posted) {
                    std::scoped_lock lock(Mutex);
                    PingOutstanding = false;
                }
                return;
            }
            if (!stalled) return;

            auto const step = Step.load();
            Log.Write(std::format(
                L"[UiStall] warning: UI thread blocked for {} ms, step={}", stalled->count(), step ? step : L"none"));
            if (!writeDump || !Dump) return;
            std::optional<std::filesystem::path> path;
            try {
                path = Dump();
            } catch (...) {
            }
            if (path) {
                Log.Write(std::format(L"[UiStall] dump written: {}", path->filename().wstring()));
            } else {
                Log.Write(L"[UiStall] warning: dump could not be written");
            }
        } catch (...) {
            Log.UnknownException(L"[UiStall] tick failed");
        }
    }

    void Answer() noexcept {
        try {
            auto const now = CurrentTime();
            std::optional<std::chrono::milliseconds> blocked;
            {
                std::scoped_lock lock(Mutex);
                if (!PingOutstanding) return;
                PingOutstanding = false;
                if (std::exchange(StallReported, false)) {
                    blocked = std::chrono::duration_cast<std::chrono::milliseconds>(now - PingSentAt);
                }
            }
            if (blocked) Log.Write(std::format(L"[UiStall] UI thread answered again after {} ms", blocked->count()));
        } catch (...) {
        }
    }

    void Stop() noexcept {
        {
            std::scoped_lock lock(Mutex);
            Stopped = true;
        }
        if (!Timer) return;
        SetThreadpoolTimer(Timer.get(), nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(Timer.get(), TRUE);
        Timer.reset();
    }
};

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Step Scope ////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

UiStallMonitor::StepScope::StepScope(std::shared_ptr<State> state, wchar_t const* previous) noexcept
    : m_state(std::move(state)), m_previous(previous) {}

UiStallMonitor::StepScope::StepScope(StepScope&& other) noexcept
    : m_state(std::move(other.m_state)), m_previous(other.m_previous) {}

UiStallMonitor::StepScope::~StepScope() {
    if (m_state) m_state->Step.store(m_previous);
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Constructors //////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

UiStallMonitor::UiStallMonitor(util::LogSink log, PostPing post, WriteDump dump)
    : UiStallMonitor(std::move(log), std::move(post), std::move(dump), Options{}) {}

UiStallMonitor::UiStallMonitor(util::LogSink log, PostPing post, WriteDump dump, Options options)
    : m_state(std::make_shared<State>()) {
    m_state->Log = std::move(log);
    m_state->Post = std::move(post);
    m_state->Dump = std::move(dump);
    m_state->Threshold = options.Threshold;
    m_state->Now = std::move(options.Now);
    if (!options.StartTimer) return;

    m_state->Timer.reset(CreateThreadpoolTimer(&State::OnTimer, m_state.get(), nullptr));
    if (!m_state->Timer) {
        m_state->Log.Write(L"[UiStall] warning: timer unavailable, UI stall detection disabled");
        return;
    }
    auto const period = static_cast<DWORD>(std::max<long long>(options.Interval.count(), 1));
    LARGE_INTEGER relative{};
    relative.QuadPart = -static_cast<LONGLONG>(period) * 10'000LL;
    FILETIME dueTime{relative.LowPart, static_cast<DWORD>(relative.HighPart)};
    SetThreadpoolTimer(m_state->Timer.get(), &dueTime, period, period / 4);
}

UiStallMonitor::~UiStallMonitor() {
    Stop();
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void UiStallMonitor::Stop() noexcept {
    m_state->Stop();
}

void UiStallMonitor::Answer() noexcept {
    m_state->Answer();
}

UiStallMonitor::StepScope UiStallMonitor::EnterStep(wchar_t const* step) noexcept {
    return StepScope(m_state, m_state->Step.exchange(step));
}

void UiStallMonitor::Tick() noexcept {
    m_state->Tick();
}
