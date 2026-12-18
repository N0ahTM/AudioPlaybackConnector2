#pragma once

#include <util/Logger.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// UI Stall Monitor //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

// Detects a UI thread that stops answering, for hangs that Windows reports without a stack. A threadpool timer
// queues a ping for the UI thread every interval and Answer records the reply there. A ping that stays unanswered
// for the threshold is logged once with the step the UI thread last entered, and the first stall of a session
// writes one local minidump. The timer never waits for the UI thread.
class UiStallMonitor {
    struct State;

public:
    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Types /////////////////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    using Clock = std::chrono::steady_clock;
    // Queues a call of Answer on the UI thread. Runs on the timer thread: it must not wait. False when nothing was
    // queued.
    using PostPing = std::function<bool()>;
    // Writes a minidump of this process and returns its path, or nothing on failure.
    using WriteDump = std::function<std::optional<std::filesystem::path>()>;

    struct Options {
        std::chrono::milliseconds Interval{1000};
        std::chrono::milliseconds Threshold{3000};
        // Tests drive Tick themselves and inject the clock.
        bool StartTimer = true;
        std::function<Clock::time_point()> Now;
    };

    // Names the work the UI thread does until the scope ends, then restores the previous step. Scopes nest on the
    // UI thread and are never reassigned.
    class StepScope {
    public:
        StepScope(std::shared_ptr<State> state, wchar_t const* previous) noexcept;
        StepScope(StepScope&& other) noexcept;
        StepScope& operator=(StepScope&&) = delete;
        StepScope(StepScope const&) = delete;
        StepScope& operator=(StepScope const&) = delete;
        ~StepScope();

    private:
        std::shared_ptr<State> m_state;
        wchar_t const* m_previous = nullptr;
    };

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Constructors //////////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    // An overload instead of a defaulted Options argument: clang rejects the member initializers of a nested type
    // in a default argument of its enclosing class.
    UiStallMonitor(util::LogSink log, PostPing post, WriteDump dump);
    UiStallMonitor(util::LogSink log, PostPing post, WriteDump dump, Options options);
    ~UiStallMonitor();
    UiStallMonitor(UiStallMonitor const&) = delete;
    UiStallMonitor& operator=(UiStallMonitor const&) = delete;

    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    // Disarms the timer and waits for a running tick, never for the UI thread. Idempotent.
    void Stop() noexcept;

    // UI thread: the reply to the outstanding ping.
    void Answer() noexcept;

    // UI thread. step must be a string literal; it is written to the log if the UI thread stalls inside the scope.
    [[nodiscard]] StepScope EnterStep(wchar_t const* step) noexcept;

    // One timer period. The native timer calls it; tests call it directly.
    void Tick() noexcept;

private:
    /*------------------------------------------------------------------------------------------------------------*/
    /*//////// Member Variables //////////////////////////////////////////////////////////////////////////////////*/
    /*------------------------------------------------------------------------------------------------------------*/

    std::shared_ptr<State> m_state;
};
