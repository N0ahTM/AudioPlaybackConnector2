[![Build](https://github.com/N0ahTM/AudioPlaybackConnector2/actions/workflows/build.yml/badge.svg)](https://github.com/N0ahTM/AudioPlaybackConnector2/actions/workflows/build.yml)
[![CodeQL](https://github.com/N0ahTM/AudioPlaybackConnector2/actions/workflows/codeql.yml/badge.svg)](https://github.com/N0ahTM/AudioPlaybackConnector2/actions/workflows/codeql.yml)
[![GitHub release (latest by date)](https://img.shields.io/github/v/release/N0ahTM/AudioPlaybackConnector2)](https://github.com/N0ahTM/AudioPlaybackConnector2/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/N0ahTM/AudioPlaybackConnector2/total?label=downloads)](https://github.com/N0ahTM/AudioPlaybackConnector2/releases)
[![License](https://img.shields.io/github/license/N0ahTM/AudioPlaybackConnector2)](LICENSE)
[![C++](https://img.shields.io/badge/C%2B%2B-26_draft-00599C?logo=c%2B%2B)](https://en.cppreference.com/)

<a href="https://get.microsoft.com/installer/download/9n366pgkjz0k?referrer=appbadge" target="_self">
  <img src="https://get.microsoft.com/images/en-us%20dark.svg" width="200" alt="Download from the Microsoft Store">
</a>

AudioPlaybackConnector2 plays audio from a paired Bluetooth source through a Windows PC using the [AudioPlaybackConnection API](https://learn.microsoft.com/windows/apps/develop/media-playback/enable-remote-audio-playback). It is a per-user tray app built with WinUI 3 and C++/WinRT.

![Tray picker and settings](https://github.com/user-attachments/assets/7ab25257-97bd-4f80-93a1-1d17a802dd31)

## Quick Start

1. Pair your Bluetooth audio source with Windows.
2. [Download the Microsoft Store installer](https://get.microsoft.com/installer/download/9n366pgkjz0k?referrer=appbadge) or [open the Store listing](https://apps.microsoft.com/detail/9n366pgkjz0k).
3. Left-click the tray icon; select a device to connect or disconnect. Use **…** for device options, or the gear for Settings.

Requires Windows 10 2004 (build 19041) or newer, an A2DP-capable Bluetooth adapter and a paired A2DP source.

## Features

- Tray-only picker; double-click toggles the default or last connected device. A bulk disconnect action is available for multiple connections.
- Automatic recovery when a connected device streams but Windows delivers no audio; no Bluetooth reconnect needed.
- Device aliases; global/per-device startup and reconnect policies; optional incoming connections initiated by the phone.
- Privacy redaction, diagnostics, local crash reports, connection notifications and animated theme-aware tray status.
- Start with Windows, saved settings-window placement and eight UI languages: English, German, French, Spanish, Japanese, Korean, Simplified and Traditional Chinese.
- Scriptable `apc2ctl` CLI; updates managed by Microsoft Store or Windows App Installer.

```powershell
apc2ctl list --json
apc2ctl connect --name "Device Name"
apc2ctl toggle --default
```

See [Usage](docs/USAGE.md) and the [CLI reference](docs/CLI.md) for controls, selectors, privacy and exit codes.

## Known limitations

- Windows can stop delivering audio from a device that is connected and streaming. The app detects this and restarts the capture path automatically; **Help > Restart audio** does the same on demand. Background: [#1](https://github.com/N0ahTM/AudioPlaybackConnector2/issues/1).
- Windows may ignore a per-app A2DP Sink output choice and use the default output. See [#13](https://github.com/N0ahTM/AudioPlaybackConnector2/issues/13) and [Troubleshooting](docs/TROUBLESHOOTING.md).

## Installation Notes

The Microsoft Store installer selects x64 or ARM64, installs dependencies and keeps the app up to date.

For advanced installation, see the [GitHub package instructions](docs/INSTALLATION.md). The self-signed `.appinstaller` supports automatic updates. The `.msixbundle` requires manual updates. Both use a separate identity from the Store app.

## Privacy and Crash Reports

Settings stay in the current user profile. Version 0.9.1 preferences migrate on upgrade; unsupported or damaged files are preserved before defaults are used. The app sends no usage telemetry or update queries. Privacy mode redacts known device details; CLI `--raw` explicitly requests real identifiers. App-created reports and minidumps remain local unless shared; minidumps may contain sensitive memory. Windows Error Reporting handles fatal faults separately under your Windows diagnostic consent and policy.

## Documentation

[Documentation index](docs/README.md) · [Contributing](CONTRIBUTING.md) · [Security policy](SECURITY.md) · [Changelog](CHANGELOG.md)

Use [Discussions](https://github.com/N0ahTM/AudioPlaybackConnector2/discussions) for questions, ideas and translation coordination; [Issues](https://github.com/N0ahTM/AudioPlaybackConnector2/issues) for reproducible defects.

## Credits

Inspired by [ysc3839/AudioPlaybackConnector](https://github.com/ysc3839/AudioPlaybackConnector).

## License

[MIT](LICENSE).


## Build from source

Clone with Git tags and follow the [build instructions](CONTRIBUTING.md). The [app](src/App), [runtime](src/CoreRuntime), [CLI](src/Control), [packaging project](src/Package) and [tests](tests/CoreTests) build without production credentials.
