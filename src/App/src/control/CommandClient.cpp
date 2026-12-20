#include <control/CommandClient.hpp>
#include <control/CommandPipeIo.hpp>

#include <bcrypt.h>

#include <algorithm>
#include <atomic>

namespace apc::control::client {
namespace {
SendResult ReplayIndeterminate(Transport& transport,
                               Request const& request,
                               Response& response,
                               ServerIdentityPtr const& server,
                               std::uint64_t overallDeadline) {
    if (!server) return SendResult::Indeterminate;
    constexpr std::size_t c_maxReplayAttempts = 2;
    for (std::size_t attempt = 0; attempt < c_maxReplayAttempts; ++attempt) {
        if (RemainingWait(overallDeadline) == 0) break;
        ServerIdentityPtr ignored;
        const auto result = transport.TrySendOnce(request, response, 2000, overallDeadline, ignored, server);
        if (result == AttemptResult::Complete) return SendResult::Complete;
        if (result == AttemptResult::ServerChanged || result == AttemptResult::Rejected) break;
    }
    return SendResult::Indeterminate;
}
} // namespace

CorrelationId CreateCorrelationId() noexcept {
    CorrelationId value;
    if (BCryptGenRandom(nullptr,
                        reinterpret_cast<PUCHAR>(&value),
                        static_cast<ULONG>(sizeof(value)),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 &&
        !value.Empty()) {
        return value;
    }

    static std::atomic_uint64_t fallbackSequence = 0;
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    value.High = static_cast<uint64_t>(counter.QuadPart) ^ GetTickCount64() ^
                 (static_cast<uint64_t>(GetCurrentProcessId()) << 32);
    value.Low = ++fallbackSequence ^ (static_cast<uint64_t>(GetCurrentThreadId()) << 32);
    if (value.Empty()) value.Low = 1;
    return value;
}

SendResult SendRequest(Transport& transport,
                       Request const& request,
                       Response& response,
                       DWORD initialWaitMs,
                       DWORD launchWaitMs,
                       DWORD overallTimeoutMs) {
    if (!IsRequestValid(request)) return SendResult::InvalidRequest;

    const auto overallDeadline = DeadlineAfter(std::max<DWORD>(1, overallTimeoutMs));
    ServerIdentityPtr server;
    ServerIdentityPtr noExpectedServer;
    const auto firstAttempt =
        transport.TrySendOnce(request, response, initialWaitMs, overallDeadline, server, noExpectedServer);
    if (firstAttempt == AttemptResult::Complete) return SendResult::Complete;
    if (firstAttempt == AttemptResult::Indeterminate) {
        return ReplayIndeterminate(transport, request, response, server, overallDeadline);
    }
    if (firstAttempt == AttemptResult::ServerChanged) return SendResult::Unavailable;

    if (request.Command == CommandType::Status || RemainingWait(overallDeadline) == 0 ||
        !transport.LaunchPackagedApp()) {
        return SendResult::Unavailable;
    }

    ServerIdentityPtr launchedServer;
    const auto launchedAttempt =
        transport.TrySendOnce(request, response, launchWaitMs, overallDeadline, launchedServer, noExpectedServer);
    if (launchedAttempt == AttemptResult::Complete) return SendResult::Complete;
    if (launchedAttempt == AttemptResult::Indeterminate) {
        return ReplayIndeterminate(transport, request, response, launchedServer, overallDeadline);
    }
    return SendResult::Unavailable;
}

} // namespace apc::control::client
