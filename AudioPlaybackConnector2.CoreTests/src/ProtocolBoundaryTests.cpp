#include "TestCheck.hpp"

#include <control/CommandProtocol.hpp>
#include <control/CommandPipeIo.hpp>

#include <wil/resource.h>

#include <atomic>
#include <cstdint>
#include <string_view>
#include <thread>

namespace {

bool CreatePipePair(wil::unique_hfile& server, wil::unique_hfile& client) {
    static std::atomic_uint32_t counter = 0;
    const auto name = L"\\\\.\\pipe\\AudioPlaybackConnector2.CoreTests." + std::to_wstring(GetCurrentProcessId()) +
                      L"." + std::to_wstring(++counter);
    server.reset(CreateNamedPipeW(name.c_str(),
                                  PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                  PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                  1,
                                  apc::control::c_pipeBufferBytes,
                                  apc::control::c_pipeBufferBytes,
                                  0,
                                  nullptr));
    if (!server) return false;

    wil::unique_handle connected(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!connected) return false;
    OVERLAPPED overlapped{};
    overlapped.hEvent = connected.get();
    if (ConnectNamedPipe(server.get(), &overlapped)) return false;
    if (GetLastError() != ERROR_IO_PENDING) return false;

    client.reset(CreateFileW(
        name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
    if (!client) return false;
    if (WaitForSingleObject(connected.get(), 1000) != WAIT_OBJECT_0) return false;

    DWORD transferred = 0;
    return GetOverlappedResult(server.get(), &overlapped, &transferred, FALSE) != FALSE;
}

void TestCommandProtocolRoundTrip() {
    wil::unique_hfile server;
    wil::unique_hfile client;
    Check(CreatePipePair(server, client), "overlapped test pipe must connect");
    if (!server || !client) return;

    apc::control::Request sentRequest;
    sentRequest.Command = apc::control::CommandType::Connect;
    sentRequest.Target = apc::control::TargetKind::Id;
    sentRequest.Flags = apc::control::CommandFlagJson;
    sentRequest.Payload = L"device-id";
    sentRequest.CorrelationId = {0x1111222233334444, 0x5555666677778888};
    auto deadline = apc::control::DeadlineAfter(1000);
    Check(apc::control::WriteRequest(client.get(), sentRequest, nullptr, deadline) == apc::control::IoStatus::Success,
          "request write must complete");

    apc::control::Request receivedRequest;
    Check(apc::control::ReadRequest(server.get(), receivedRequest, nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "request read must complete");
    Check(receivedRequest.Command == sentRequest.Command && receivedRequest.Target == sentRequest.Target &&
              receivedRequest.Flags == sentRequest.Flags && receivedRequest.Payload == sentRequest.Payload &&
              receivedRequest.CorrelationId == sentRequest.CorrelationId,
          "request fields must survive a pipe round trip");

    apc::control::Response sentResponse{apc::control::ExitCode::Success, L"response", sentRequest.CorrelationId};
    Check(apc::control::WriteResponse(server.get(), sentResponse, nullptr, deadline) == apc::control::IoStatus::Success,
          "response write must complete");
    apc::control::Response receivedResponse;
    Check(apc::control::ReadResponse(client.get(), receivedResponse, nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "response read must complete");
    Check(receivedResponse.Code == sentResponse.Code && receivedResponse.Payload == sentResponse.Payload &&
              receivedResponse.CorrelationId == sentResponse.CorrelationId,
          "response fields must survive a pipe round trip");

    Check(apc::control::WriteAcknowledgement(client.get(), sentRequest.CorrelationId, nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "response acknowledgement must be written");
    Check(apc::control::ReadAcknowledgement(server.get(), sentRequest.CorrelationId, nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "response acknowledgement must preserve correlation");
}

void TestCommandProtocolDelayedResponseReader() {
    wil::unique_hfile server;
    wil::unique_hfile client;
    Check(CreatePipePair(server, client), "delayed-reader pipe must connect");
    if (!server || !client) return;

    constexpr apc::control::CorrelationId correlation{0xABCDEF0123456789, 0x1020304050607080};
    apc::control::Response sent{apc::control::ExitCode::Success, L"delayed-response", correlation};
    std::atomic writeSucceeded = false;
    std::atomic acknowledgementReceived = false;
    std::jthread serverFlow([&] {
        const auto deadline = apc::control::DeadlineAfter(2000);
        writeSucceeded =
            apc::control::WriteResponse(server.get(), sent, nullptr, deadline) == apc::control::IoStatus::Success;
        acknowledgementReceived = apc::control::ReadAcknowledgement(server.get(), correlation, nullptr, deadline) ==
                                  apc::control::IoStatus::Success;
        DisconnectNamedPipe(server.get());
    });

    Sleep(100);
    apc::control::Response received;
    const auto deadline = apc::control::DeadlineAfter(2000);
    Check(apc::control::ReadResponse(client.get(), received, nullptr, deadline) == apc::control::IoStatus::Success,
          "server must retain a completed response until a delayed client reads it");
    Check(received.CorrelationId == correlation && received.Payload == sent.Payload,
          "delayed response must remain intact");
    Check(apc::control::WriteAcknowledgement(client.get(), correlation, nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "delayed client must acknowledge the complete response");
    serverFlow.join();
    Check(writeSucceeded.load() && acknowledgementReceived.load(),
          "server must observe delivery acknowledgement before disconnecting");
}

void TestCommandProtocolStrictValidation() {
    apc::control::Request request;
    request.Command = apc::control::CommandType::ToggleLast;
    request.Target = apc::control::TargetKind::Default;
    request.CorrelationId = {1, 2};
    Check(apc::control::IsRequestValid(request), "default-target toggle must remain valid");

    request.Target = apc::control::TargetKind::Id;
    request.Payload = L"device-id";
    Check(apc::control::IsRequestValid(request), "explicit-target toggle must remain valid");

    request.Flags = 0x80000000;
    Check(!apc::control::IsRequestValid(request), "unknown request flags must be rejected");
    request.Flags = apc::control::CommandFlagNone;
    request.Payload.push_back(L'\0');
    Check(!apc::control::IsRequestValid(request), "embedded NUL payloads must be rejected");

    request = {};
    request.Command = apc::control::CommandType::Show;
    request.CorrelationId = {3, 4};
    Check(apc::control::IsRequestValid(request), "payload-free show command must be valid");
    request.Payload = L"unexpected";
    Check(!apc::control::IsRequestValid(request), "show payloads must be rejected");
}

void TestCommandProtocolAcceptsEveryCommand() {
    using apc::control::CommandType;
    for (std::uint32_t value = 0; value <= 32; ++value) {
        bool const retired = value == 5 || value == 8;
        bool const expected = value >= static_cast<std::uint32_t>(CommandType::List) &&
                              value <= static_cast<std::uint32_t>(CommandType::RefreshAudio) && !retired;
        Check(apc::control::IsKnownCommand(value) == expected,
              "every current command and no retired or unknown value must be known");
    }

    apc::control::Request request;
    request.Command = CommandType::RefreshAudio;
    request.CorrelationId = {5, 6};
    Check(apc::control::IsRequestValid(request), "refresh-audio without a target must be valid");
    request.Target = apc::control::TargetKind::Last;
    Check(apc::control::IsRequestValid(request), "refresh-audio for the last device must be valid");
    request.Target = apc::control::TargetKind::Name;
    request.Payload = L"Phone";
    Check(apc::control::IsRequestValid(request), "refresh-audio for a named device must be valid");

    apc::control::RequestHeader header;
    header.CorrelationLow = 1;
    header.Command = static_cast<std::uint32_t>(CommandType::RefreshAudio);
    Check(apc::control::IsRequestHeaderValid(header), "the server must accept a refresh-audio header");
    header.Command = 5;
    Check(!apc::control::IsRequestHeaderValid(header), "the server must reject the retired reconnect command");
}

void TestCommandProtocolTimeoutAndCancellation() {
    {
        wil::unique_hfile server;
        wil::unique_hfile client;
        Check(CreatePipePair(server, client), "timeout test pipe must connect");
        apc::control::Request request;
        const auto started = GetTickCount64();
        const auto status = apc::control::ReadRequest(server.get(), request, nullptr, apc::control::DeadlineAfter(50));
        Check(status == apc::control::IoStatus::Timeout, "silent clients must hit the absolute read deadline");
        Check(GetTickCount64() - started < 1000, "read timeout must remain bounded");
    }

    {
        wil::unique_hfile server;
        wil::unique_hfile client;
        Check(CreatePipePair(server, client), "cancellation test pipe must connect");
        wil::unique_handle stopEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        std::jthread cancel([event = stopEvent.get()] {
            Sleep(20);
            SetEvent(event);
        });
        apc::control::Request request;
        const auto started = GetTickCount64();
        const auto status =
            apc::control::ReadRequest(server.get(), request, stopEvent.get(), apc::control::DeadlineAfter(2000));
        Check(status == apc::control::IoStatus::Cancelled, "stop events must cancel pending overlapped reads");
        Check(GetTickCount64() - started < 1000, "read cancellation must remain bounded");
    }
}

void TestCommandProtocolRejectsInvalidHeader() {
    wil::unique_hfile server;
    wil::unique_hfile client;
    Check(CreatePipePair(server, client), "invalid-header test pipe must connect");
    if (!server || !client) return;

    apc::control::RequestHeader invalidHeader;
    invalidHeader.CorrelationHigh = 1;
    invalidHeader.CorrelationLow = 2;
    invalidHeader.Command = static_cast<uint32_t>(apc::control::CommandType::Show);
    invalidHeader.Target = static_cast<uint32_t>(apc::control::TargetKind::None);
    invalidHeader.PayloadBytes = apc::control::c_maxPayloadBytes + sizeof(wchar_t);
    const auto deadline = apc::control::DeadlineAfter(1000);
    Check(apc::control::WriteExact(client.get(), &invalidHeader, sizeof(invalidHeader), nullptr, deadline) ==
              apc::control::IoStatus::Success,
          "invalid test header must be written");
    apc::control::Request request;
    Check(apc::control::ReadRequest(server.get(), request, nullptr, deadline) == apc::control::IoStatus::InvalidData,
          "oversized payload headers must be rejected before allocation");
}

} // namespace

int RunProtocolBoundaryTests() {
    TestCommandProtocolRoundTrip();
    TestCommandProtocolDelayedResponseReader();
    TestCommandProtocolStrictValidation();
    TestCommandProtocolAcceptsEveryCommand();
    TestCommandProtocolTimeoutAndCancellation();
    TestCommandProtocolRejectsInvalidHeader();
    return g_failures;
}