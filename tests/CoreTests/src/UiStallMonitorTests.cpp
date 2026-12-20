#include "TestCheck.hpp"

#include <app/UiStallMonitor.hpp>
#include <util/Logger.hpp>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace std::chrono_literals;

std::string Read(std::filesystem::path const& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>{file}, {}};
}

std::size_t Count(std::string_view text, std::string_view needle) {
    std::size_t count = 0;
    for (auto at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + needle.size()))
        ++count;
    return count;
}

std::filesystem::path TestDirectory() {
    auto directory = std::filesystem::temp_directory_path() /
                     std::format(L"APC-UiStall-{}-{}", GetCurrentProcessId(), GetTickCount64());
    std::filesystem::create_directories(directory);
    return directory;
}

void TestStallIsLoggedOnceWithItsStepAndOneDumpPerSession() {
    auto const path = TestDirectory() / L"stall.log";
    util::Logger logger(path, 1000, 2 * 1024 * 1024, 0ms);
    UiStallMonitor::Clock::time_point now{};
    int posts = 0;
    int dumps = 0;
    UiStallMonitor monitor(
        logger.Sink(),
        [&] {
            ++posts;
            return true;
        },
        [&] {
            ++dumps;
            return std::optional<std::filesystem::path>(L"UiStall_test.dmp");
        },
        {.StartTimer = false, .Now = [&] { return now; }});

    monitor.Tick();
    Check(posts == 1, "the first tick must post a ping");
    monitor.Answer();
    now += 1s;
    monitor.Tick();
    Check(posts == 2, "an answered ping must be followed by a new one");

    {
        auto const step = monitor.EnterStep(L"power-suspend");
        now += 2s;
        monitor.Tick();
        Check(dumps == 0, "a ping below the threshold must not be a stall");
        now += 2s;
        monitor.Tick();
        Check(dumps == 1, "the first stall of a session must write a dump");
        now += 5s;
        monitor.Tick();
        Check(posts == 2 && dumps == 1, "a reported stall must not be reported or pinged again");
    }
    monitor.Answer();
    now += 1s;
    monitor.Tick();
    now += 4s;
    monitor.Tick();
    Check(posts == 3 && dumps == 1, "a later stall must be logged without another dump");
    monitor.Stop();
    Check(logger.Shutdown(5s), "the logger must drain the stall records");

    auto const text = Read(path);
    Check(Count(text, "[UiStall] warning: UI thread blocked for 4000 ms, step=power-suspend") == 1,
          "the stall record must name its duration and step once");
    Check(Count(text, "[UiStall] dump written: UiStall_test.dmp") == 1, "the dump must be recorded by name");
    Check(Count(text, "[UiStall] UI thread answered again after 9000 ms") == 1,
          "the answer after a stall must record how long the UI thread was blocked");
    Check(Count(text, "step=none") == 1, "a stall outside any step must say so");
}

void TestStepScopesNestAndRestore() {
    auto const path = TestDirectory() / L"steps.log";
    util::Logger logger(path, 1000, 2 * 1024 * 1024, 0ms);
    UiStallMonitor::Clock::time_point now{};
    UiStallMonitor monitor(logger.Sink(), [] { return true; }, {}, {.StartTimer = false, .Now = [&] { return now; }});
    auto const stall = [&] {
        monitor.Tick();
        now += 3s;
        monitor.Tick();
        monitor.Answer();
    };
    {
        auto const outer = monitor.EnterStep(L"outer");
        {
            auto inner = monitor.EnterStep(L"inner");
            auto const moved = std::move(inner);
            stall();
        }
        stall();
    }
    stall();
    monitor.Stop();
    Check(logger.Shutdown(5s), "the logger must drain the step records");
    auto const text = Read(path);
    auto const inner = text.find("step=inner");
    auto const outer = text.find("step=outer");
    auto const none = text.find("step=none");
    Check(inner != std::string::npos && outer != std::string::npos && none != std::string::npos && inner < outer &&
              outer < none,
          "a moved inner scope must keep its step and every scope must restore the step it replaced");
}

void TestUnqueuedPingIsRetriedAndNeverAStall() {
    UiStallMonitor::Clock::time_point now{};
    int attempts = 0;
    int dumps = 0;
    UiStallMonitor monitor(
        {},
        [&] {
            ++attempts;
            return false;
        },
        [&] {
            ++dumps;
            return std::optional<std::filesystem::path>{};
        },
        {.StartTimer = false, .Now = [&] { return now; }});
    for (int i = 0; i < 10; ++i) {
        monitor.Tick();
        now += 1s;
    }
    Check(attempts == 10 && dumps == 0, "a ping that could not be queued must be retried, not counted as a stall");
}

void TestNativeTimerStopsAndStopIsIdempotent() {
    std::atomic<int> posts{0};
    UiStallMonitor monitor({},
                           [&] {
                               posts.fetch_add(1);
                               return false;
                           },
                           {},
                           {.Interval = 10ms});
    for (int i = 0; i < 200 && posts.load() < 2; ++i)
        std::this_thread::sleep_for(5ms);
    Check(posts.load() >= 2, "the native timer must tick periodically");
    monitor.Stop();
    auto const stopped = posts.load();
    std::this_thread::sleep_for(50ms);
    Check(posts.load() == stopped, "no tick may run after stop returned");
    monitor.Stop();
}

} // namespace

int RunUiStallMonitorTests() {
    TestStallIsLoggedOnceWithItsStepAndOneDumpPerSession();
    TestStepScopesNestAndRestore();
    TestUnqueuedPingIsRetriedAndNeverAStall();
    TestNativeTimerStopsAndStopIsIdempotent();
    return g_failures;
}
