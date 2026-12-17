#pragma once

class StringResources;

#include <util/Logger.hpp>

#include <filesystem>
#include <memory>
#include <string>

namespace util::crash {

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

namespace details {
struct CrashContext;
}

// The application root owns the one process registration. Construction and
// destruction are serialized on its UI thread; native callbacks may run anywhere.
class CrashHandlers {
public:
    explicit CrashHandlers(EmergencyLog emergency);
    ~CrashHandlers() noexcept;
    CrashHandlers(CrashHandlers const&) = delete;
    CrashHandlers& operator=(CrashHandlers const&) = delete;

private:
    std::unique_ptr<details::CrashContext> m_context;
};

void CheckAndPromptCrashReports(std::filesystem::path const& logPath, StringResources const& strings);

// Writes a minidump of this process with the stacks of all threads. For a live process, from a thread other than
// the one being diagnosed; never from a crash handler.
[[nodiscard]] bool WriteProcessDump(std::filesystem::path const& path) noexcept;

// File version of the running executable and the Windows build, as written into crash reports and the log.
[[nodiscard]] std::wstring AppVersionText();
[[nodiscard]] std::wstring WindowsVersionText();

} // namespace util::crash
