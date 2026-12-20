#include <core/AudioStreamPlatform.hpp>

#include <windows.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wil/com.h>
#include <wil/resource.h>

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace apc::audio {
namespace {

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Windows Audio Stream Platform /////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

// Windows exposes a connected A2DP source as a capture endpoint ("<name> A2DP SNK") that
// IMMDeviceEnumerator::EnumAudioEndpoints does not list. The audio service renders it through a loopback
// session whose identifier ends in "%b{capture endpoint GUID}"; that session is the volume mixer entry.
constexpr std::wstring_view c_sessionEndpointMarker = L"%b{";
constexpr std::wstring_view c_captureEndpointPrefix = L"{0.0.1.00000000}.";
constexpr std::wstring_view c_nullGuid = L"{00000000-0000-0000-0000-000000000000}";
constexpr std::size_t c_guidLength = 38;

struct Binding {
    std::wstring CaptureEndpointId;
    std::wstring EndpointTag;
    std::wstring RenderEndpointId;
};

struct SessionMatch {
    wil::com_ptr_nothrow<IAudioSessionControl2> Control;
    std::wstring RenderEndpointId;
    std::wstring EndpointGuid;
};

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view left, std::wstring_view right) noexcept {
    return CompareStringOrdinal(
               left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE) ==
           CSTR_EQUAL;
}

[[nodiscard]] bool EndsWithIgnoreCase(std::wstring_view text, std::wstring_view suffix) noexcept {
    return text.size() >= suffix.size() && EqualsIgnoreCase(text.substr(text.size() - suffix.size()), suffix);
}

// Returns the "{guid}" that follows the last "%b" of a session identifier, or empty.
[[nodiscard]] std::wstring_view EndpointGuidOf(std::wstring_view sessionIdentifier) noexcept {
    auto const marker = sessionIdentifier.rfind(c_sessionEndpointMarker);
    if (marker == std::wstring_view::npos) return {};
    auto const guid = sessionIdentifier.substr(marker + c_sessionEndpointMarker.size() - 1);
    if (guid.size() != c_guidLength || guid.back() != L'}' || EqualsIgnoreCase(guid, c_nullGuid)) return {};
    return guid;
}

[[nodiscard]] std::wstring DeviceIdOf(IMMDevice* device) {
    wil::unique_cotaskmem_string id;
    if (!device || FAILED(device->GetId(&id)) || !id) return {};
    return id.get();
}

class WindowsAudioStreamPlatform final : public AudioStreamPlatform {
public:
    [[nodiscard]] AudioStreamObservation Observe(std::wstring const& deviceId) override {
        AudioStreamObservation observation;
        auto enumerator = Enumerator();
        if (!enumerator) return observation;

        SessionMatch session;
        auto binding = m_bindings.find(deviceId);
        if (binding == m_bindings.end()) {
            auto discovered = Discover(enumerator.get(), deviceId, session);
            if (!discovered) return observation;
            binding = m_bindings.insert_or_assign(deviceId, std::move(*discovered)).first;
        }

        wil::com_ptr_nothrow<IMMDevice> endpoint;
        DWORD state = 0;
        if (FAILED(enumerator->GetDevice(binding->second.CaptureEndpointId.c_str(), &endpoint)) || !endpoint ||
            FAILED(endpoint->GetState(&state)) || state != DEVICE_STATE_ACTIVE) {
            m_bindings.erase(binding);
            return observation;
        }
        observation.EndpointTag = binding->second.EndpointTag;
        observation.Sample.EndpointFound = true;
        observation.Sample.IsStreaming = ReadJackConnected(endpoint.get());

        wil::com_ptr_nothrow<IAudioMeterInformation> meter;
        float peak = 0.0F;
        if (SUCCEEDED(endpoint->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, meter.put_void())) &&
            meter && SUCCEEDED(meter->GetPeakValue(&peak))) {
            observation.Sample.Peak = peak;
        }

        if (!session.Control) session = FindSession(enumerator.get(), binding->second);
        if (session.Control) {
            binding->second.RenderEndpointId = session.RenderEndpointId;
            wil::com_ptr_nothrow<ISimpleAudioVolume> volume;
            BOOL muted = FALSE;
            wil::unique_cotaskmem_string instance;
            if (!session.RenderEndpointId.empty() &&
                SUCCEEDED(session.Control->GetSessionInstanceIdentifier(&instance)) && instance && *instance.get() &&
                SUCCEEDED(session.Control.query_to(&volume)) && volume && SUCCEEDED(volume->GetMute(&muted))) {
                observation.Session = {std::move(session.RenderEndpointId), instance.get()};
                observation.Sample.SessionFound = true;
                observation.Sample.SessionMuted = muted != FALSE;
                AudioSessionState sessionState = AudioSessionStateInactive;
                if (SUCCEEDED(session.Control->GetState(&sessionState))) {
                    observation.Sample.SessionActive = sessionState == AudioSessionStateActive;
                }
            }
        }
        return observation;
    }

    [[nodiscard]] bool SetSessionMute(AudioStreamSession const& session, bool muted) override {
        auto enumerator = Enumerator();
        wil::com_ptr_nothrow<IMMDevice> render;
        if (!enumerator || FAILED(enumerator->GetDevice(session.RenderEndpointId.c_str(), &render)) || !render) {
            return false;
        }
        bool applied = false;
        ForEachSession(render.get(), [&](auto const& control, std::wstring_view) {
            wil::unique_cotaskmem_string instance;
            if (FAILED(control->GetSessionInstanceIdentifier(&instance)) || !instance ||
                session.InstanceId != instance.get()) {
                return false;
            }
            wil::com_ptr_nothrow<ISimpleAudioVolume> volume;
            applied = SUCCEEDED(control.query_to(&volume)) && volume &&
                      SUCCEEDED(volume->SetMute(muted ? TRUE : FALSE, nullptr));
            return true;
        });
        return applied;
    }

private:
    [[nodiscard]] static wil::com_ptr_nothrow<IMMDeviceEnumerator> Enumerator() noexcept {
        wil::com_ptr_nothrow<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            return {};
        }
        return enumerator;
    }

    // True while the source streams. The driver reports this through the jack description of the bridge pin.
    [[nodiscard]] static std::optional<bool> ReadJackConnected(IMMDevice* endpoint) noexcept {
        wil::com_ptr_nothrow<IDeviceTopology> topology;
        wil::com_ptr_nothrow<IConnector> connector;
        wil::com_ptr_nothrow<IConnector> adapterConnector;
        wil::com_ptr_nothrow<IPart> part;
        wil::com_ptr_nothrow<IKsJackDescription> jack;
        UINT count = 0;
        KSJACK_DESCRIPTION description{};
        if (FAILED(endpoint->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, topology.put_void())) ||
            !topology || FAILED(topology->GetConnector(0, &connector)) || !connector ||
            FAILED(connector->GetConnectedTo(&adapterConnector)) || !adapterConnector ||
            FAILED(adapterConnector.query_to(&part)) || !part ||
            FAILED(part->Activate(CLSCTX_ALL, __uuidof(IKsJackDescription), jack.put_void())) || !jack ||
            FAILED(jack->GetJackCount(&count)) || count == 0 || FAILED(jack->GetJackDescription(0, &description))) {
            return std::nullopt;
        }
        return description.IsConnected != FALSE;
    }

    // True when the capture endpoint is fed by the KS filter that AudioPlaybackConnection addresses with
    // deviceId. The topology reports "{2}." followed by that interface path in lower case.
    [[nodiscard]] static bool IsEndpointOfDevice(IMMDevice* endpoint, std::wstring_view deviceId) noexcept {
        wil::com_ptr_nothrow<IDeviceTopology> topology;
        wil::com_ptr_nothrow<IConnector> connector;
        wil::unique_cotaskmem_string connectedTo;
        if (FAILED(endpoint->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, topology.put_void())) ||
            !topology || FAILED(topology->GetConnector(0, &connector)) || !connector ||
            FAILED(connector->GetDeviceIdConnectedTo(&connectedTo)) || !connectedTo) {
            return false;
        }
        return EndsWithIgnoreCase(connectedTo.get(), deviceId);
    }

    template <typename Visitor> static void ForEachSession(IMMDevice* renderEndpoint, Visitor&& visit) {
        wil::com_ptr_nothrow<IAudioSessionManager2> manager;
        wil::com_ptr_nothrow<IAudioSessionEnumerator> sessions;
        int count = 0;
        if (FAILED(
                renderEndpoint->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, manager.put_void())) ||
            !manager || FAILED(manager->GetSessionEnumerator(&sessions)) || !sessions ||
            FAILED(sessions->GetCount(&count))) {
            return;
        }
        for (int index = 0; index < count; ++index) {
            wil::com_ptr_nothrow<IAudioSessionControl> control;
            wil::com_ptr_nothrow<IAudioSessionControl2> control2;
            wil::unique_cotaskmem_string identifier;
            if (FAILED(sessions->GetSession(index, &control)) || !control || FAILED(control.query_to(&control2)) ||
                !control2 || FAILED(control2->GetSessionIdentifier(&identifier)) || !identifier) {
                continue;
            }
            if (visit(control2, std::wstring_view(identifier.get()))) return;
        }
    }

    template <typename Visitor>
    static void ForEachActiveRenderEndpoint(IMMDeviceEnumerator* enumerator, Visitor&& visit) {
        wil::com_ptr_nothrow<IMMDeviceCollection> endpoints;
        UINT count = 0;
        if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &endpoints)) || !endpoints ||
            FAILED(endpoints->GetCount(&count))) {
            return;
        }
        for (UINT index = 0; index < count; ++index) {
            wil::com_ptr_nothrow<IMMDevice> endpoint;
            if (FAILED(endpoints->Item(index, &endpoint)) || !endpoint) continue;
            if (visit(endpoint.get())) return;
        }
    }

    [[nodiscard]] static SessionMatch FindSessionOn(IMMDevice* renderEndpoint, std::wstring_view endpointGuid) {
        SessionMatch match;
        ForEachSession(renderEndpoint,
                       [&](wil::com_ptr_nothrow<IAudioSessionControl2> const& control, std::wstring_view identifier) {
                           if (!EqualsIgnoreCase(EndpointGuidOf(identifier), endpointGuid)) return false;
                           match.Control = control;
                           match.RenderEndpointId = DeviceIdOf(renderEndpoint);
                           match.EndpointGuid = std::wstring(endpointGuid);
                           return true;
                       });
        return match;
    }

    [[nodiscard]] static SessionMatch FindSession(IMMDeviceEnumerator* enumerator, Binding const& binding) {
        if (!binding.RenderEndpointId.empty()) {
            wil::com_ptr_nothrow<IMMDevice> render;
            if (SUCCEEDED(enumerator->GetDevice(binding.RenderEndpointId.c_str(), &render)) && render) {
                if (auto match = FindSessionOn(render.get(), binding.EndpointTag); match.Control) return match;
            }
        }
        SessionMatch match;
        ForEachActiveRenderEndpoint(enumerator, [&](IMMDevice* render) {
            match = FindSessionOn(render, binding.EndpointTag);
            return static_cast<bool>(match.Control);
        });
        return match;
    }

    // Session-first discovery: every loopback session names a capture endpoint; the one whose topology leads
    // to deviceId belongs to this connection.
    [[nodiscard]] static std::optional<Binding>
    Discover(IMMDeviceEnumerator* enumerator, std::wstring const& deviceId, SessionMatch& session) {
        std::optional<Binding> binding;
        ForEachActiveRenderEndpoint(enumerator, [&](IMMDevice* render) {
            ForEachSession(
                render, [&](wil::com_ptr_nothrow<IAudioSessionControl2> const& control, std::wstring_view identifier) {
                    auto const guid = EndpointGuidOf(identifier);
                    if (guid.empty()) return false;
                    std::wstring captureId(c_captureEndpointPrefix);
                    captureId.append(guid);
                    wil::com_ptr_nothrow<IMMDevice> capture;
                    if (FAILED(enumerator->GetDevice(captureId.c_str(), &capture)) || !capture ||
                        !IsEndpointOfDevice(capture.get(), deviceId)) {
                        return false;
                    }
                    binding = Binding{.CaptureEndpointId = std::move(captureId),
                                      .EndpointTag = std::wstring(guid),
                                      .RenderEndpointId = DeviceIdOf(render)};
                    session.Control = control;
                    session.RenderEndpointId = binding->RenderEndpointId;
                    session.EndpointGuid = binding->EndpointTag;
                    return true;
                });
            return binding.has_value();
        });
        return binding;
    }

    // Identifiers only; COM objects are acquired per call because each wake has its own apartment.
    std::unordered_map<std::wstring, Binding> m_bindings;
};

} // namespace

std::unique_ptr<AudioStreamPlatform> CreateWindowsAudioStreamPlatform() {
    return std::make_unique<WindowsAudioStreamPlatform>();
}

} // namespace apc::audio
