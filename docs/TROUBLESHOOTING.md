# Troubleshooting

## Windows reports an untrusted publisher

GitHub releases use a self-signed certificate. Download `AudioPlaybackConnector2.cer` only from the [official release page](https://github.com/N0ahTM/AudioPlaybackConnector2/releases/latest) and import it into `Cert:\CurrentUser\TrustedPeople`. If Windows rejects current-user trust with `0x800B0109`, an administrator may import the same verified certificate into `Cert:\LocalMachine\TrustedPeople`.

Never import the certificate into **Trusted Root Certification Authorities**, and never trust a copy obtained from another website. The Microsoft Store package does not need this step because Microsoft signs it after certification.

## A framework package is missing

Prefer the Microsoft Store or the `.appinstaller`; both resolve the applicable framework packages. A direct `.msixbundle` installation requires the matching x64 or ARM64 packages from the same GitHub release's `Dependencies` assets.

If Windows mentions `MicrosoftCorporationII.WinAppRuntime.Main.2` or `MicrosoftCorporationII.WinAppRuntime.Singleton`, the official [Windows App SDK downloads](https://learn.microsoft.com/windows/apps/windows-app-sdk/downloads) can repair the runtime. The release's pinned dependency packages remain the reproducible choice for manual installation.

## The `ms-appinstaller:` protocol is disabled

No policy change is required. Download the [`.appinstaller` file](https://n0ahtm.github.io/AudioPlaybackConnector2/AudioPlaybackConnector2.appinstaller) and open it locally.

## A direct MSIX installation does not update automatically

Opening the raw `.msixbundle` does not associate the installation with the App Installer feed. Open the `.appinstaller` for future automatic updates, or install each new `.msixbundle` manually. Microsoft Store installations continue to update through the Store.

## The app or a Bluetooth connection fails

1. Confirm that the device is paired and available in Windows Bluetooth settings.
2. Exit AudioPlaybackConnector2 from the tray menu and start it again.
3. Choose **Help** in the tray menu, or **? Help** in Settings, then expand diagnostics to copy the report or open the log folder.
4. Include the app version, Windows build, installation method, and reproducible steps in a bug report.

Privacy mode redacts device names and IDs. Crash dumps remain local unless you share them and may contain sensitive memory, so review them first. The same applies to the dump in the `Diagnostics` folder next to the log, which the app writes once per session when its UI stays blocked for three seconds; the log records how long it was blocked and in which step.

The app also hands fatal faults to Windows Error Reporting (WER), preserving the original exception record/context when available. Windows diagnostic settings, consent and organization policy control Microsoft's collection and submission; the app does not override them. Local crash files are separate from WER reports. A local dump does not prove that Partner Center received a report, and missing Store details do not mean there was no crash.

## A connection drops unexpectedly

Record the time of the drop, whether audio was playing, and whether the phone, Bluetooth adapter, or PC changed power state. Include your Windows build, app version, and whether reconnect is enabled globally or for that device. Copy diagnostics soon after the event; a successful reconnect alone does not identify what caused the loss.

Clicking the connected device name disconnects it intentionally; click it again to connect. Device-specific policies are under **…** in the picker; an enabled global policy is also shown there and cannot be disabled for only one device.

## Connected, but no audio

Windows can leave a connected device silent although the source is streaming: the Microsoft A2DP driver receives the audio but its capture side does not hand it to Windows ([#1](https://github.com/N0ahTM/AudioPlaybackConnector2/issues/1)). Restarting the capture pin fixes it without a Bluetooth reconnect, and muting then unmuting the device's audio session causes that restart.

The app does this automatically. While a device is connected it reads two values from the device's Windows audio endpoint: whether the source is streaming and whether any audio arrives. If a stream starts and no audio arrives for two seconds, it mutes the session until Windows has stopped the session's stream, usually within a few milliseconds and never longer than a second, unmutes it and checks again, at most twice per streaming episode. Audio returns about a quarter of a second after such a restart. Once audio has arrived in an episode, later silence in it counts as content (a pause before the source suspends, a gap between tracks) and is left alone. It also does this once after each connection when no audio is audible yet. A paused source is left alone, and a session you muted yourself is never changed.

To trigger the restart yourself, use **Help > Restart audio** in Settings or `apc2ctl refresh-audio`. The manual equivalent is to mute and unmute the entry named after the device ("… A2DP SNK") in **Settings > System > Sound > Volume mixer**.

The tray icon pulses orange from the start of a stream until its first audio arrives, including any restart in between, and then shows the device as connected. When a device still streams without audible audio after both restarts, about eight seconds after the stream started, the icon stays orange and its tooltip reads "Connected, but no audio" until audio arrives or the source stops streaming. A device that is connected but not playing never pulses, neither does a session you muted yourself, and the routine restart after each connection is only shown while a stream waits for audio.

If the device stays silent, check that the source's playback position advances and that it uses this PC as its output, then check the Windows output device and volume. Each automatic or manual restart is recorded in the app log as `[AudioStreamWatchdog]`, together with when each stream started and ended, whether it was audible and how long after its start the first audio arrived; copy the diagnostics from **Help** before changing anything else and include them in a report.

## Collect Bluetooth audio and sleep diagnostics

From a checkout, use 64-bit PowerShell 7 to capture each stage separately:

```powershell
pwsh ./scripts/test/capture-bluetooth-diagnostics.ps1 -Phase before-connect -SourceModel 'Phone model' -SourceOS 'OS version' -Observation 'Source paused; PC unlocked'
```

The collector reads the running packaged app's status and device list, Windows/build and Bluetooth driver information, audio endpoints, power settings/requests, and the last 300 lines of available app logs. It does not connect devices, start/stop the app, record audio, change power settings, or upload results. Snapshots go to `%LOCALAPPDATA%\AudioPlaybackConnector2-Diagnostics`; use `-OutputDirectory` to choose another location. Run as administrator **under the same user account** to capture `powercfg /requests`. Check `snapshot.json` for failed commands: an unavailable request list does not mean there are no requests. Review identifiers and log excerpts before sharing; this external collector does not apply the app's privacy-mode redaction.

Test the following scenarios separately, noting audible sound and the source's playback progress in `-Observation`:

| Scenario | Snapshot phases and observations |
| --- | --- |
| First connection without sound | Before connecting, after connection while playing, during failure, after **Restart audio** |
| No sound after a pause | Playing, paused (record duration), resumed, during failure, after **Restart audio** |
| Automatic sleep does not occur | Before connection, playing, paused, after disconnect, after exiting the app; record configured idle timeout, AC/battery and supported sleep states |
| Lock, suspend/resume and multiple sources | Before/after each transition; record which source plays and repeat disconnect/reconnect with two sources |

Collect the failing state **before** trying a workaround. Record whether the A2DP Sink endpoint/session appears in the Windows volume mixer; endpoint enumeration alone does not establish that its audio session exists or that sound is audible. Endpoint `State` values are 1 active, 2 disabled, 4 not present, and 8 unplugged. `NameError` preserves failures to read names of stale endpoints without hiding other endpoints. Log timestamps may predate the test; old logs are not evidence of current events.

Compare requests after disconnect and app exit with the pre-connection baseline, including the request's owner. Distinguish automatic standby, explicit suspend, Modern Standby (S0), and hibernation (S4). A disabled hibernation feature or an idle timeout of Never cannot reproduce failure to enter that state automatically. Do not use `powercfg /requestsoverride` to mask a suspected leak; this collector only lists existing overrides. See Microsoft's [powercfg reference](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/powercfg-command-line-options).

Capture evidence before **Restart audio** or a manual mute/unmute, because either ends the failing state. Silence alone still is not a reason to reconnect the Bluetooth link: the app only restarts the capture path, and only while the source reports that it is streaming. A VM can supplement lifecycle testing, but Bluetooth acceptance requires the real adapter/audio path, and guest sleep results do not establish host Modern Standby behavior. Leave unperformed hardware cases marked pending.

## A2DP Sink audio always plays through the default output device

Windows may ignore the A2DP Sink output selected in **Settings > System > Sound > Volume mixer** and use the default playback device. `AudioPlaybackConnection` exposes no supported output selector; registry modifications are not recommended.
