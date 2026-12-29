# Usage Limits Widget

A small always-on-top Windows widget that shows how much of your **Claude** and
**Antigravity** usage limits is left, and when each one resets. It sits on the
taskbar by default and can be dragged anywhere.

![The widget on the taskbar](screenshot.png)

It is a single native Win32 program that is built to be unnoticeable:

| | |
| --- | --- |
| Memory | about 4 MB private (about 22 MB working set, mostly shared Windows libraries) |
| CPU when idle | about 0.002% of a 16-thread PC |
| CPU per update | a few milliseconds |

## Features

- Session (5 hour) and weekly limits, with a countdown to each reset
- A white mark on each bar showing how much of the time window is left
- Refreshes every 5 minutes (1 to 30 from the menu), or on demand with the refresh button
- Drag to move, drag the right edge to widen the bars, Ctrl+scroll to change their height
- Tray icon: left-click to hide or show, right-click for options
- Optional **Start with Windows**

## Requirements

- Windows 10 (1703 or later) or Windows 11
- [MinGW-w64](https://winlibs.com) to build: `winget install BrechtSanders.WinLibs.POSIX.UCRT`
- For Claude limits: [Claude Code](https://claude.com/claude-code), signed in with a subscription
- For Antigravity limits: the `agy` command line tool, signed in

## Install

```powershell
git clone https://github.com/ssuvamm/usage-limits-widget.git
cd usage-limits-widget
powershell -ExecutionPolicy Bypass -File build.ps1
```

This compiles the app into `%LOCALAPPDATA%\UsageWidget` and starts it. Run the same
command again after changing the code.

To uninstall: untick **Start with Windows**, choose **Exit**, then delete
`%LOCALAPPDATA%\UsageWidget` and `%APPDATA%\UsageWidget`.

## Where the numbers come from

| Provider | Source |
| --- | --- |
| Claude | `api.anthropic.com/api/oauth/usage`, using the Claude Code sign-in in `~/.claude/.credentials.json` |
| Antigravity | `daily-cloudcode-pa.googleapis.com` (`retrieveUserQuotaSummary`), using the `agy` sign-in in Windows Credential Manager |

The Antigravity sign-in expires about hourly and the widget does not renew it itself.
When it has expired, the widget uses [T3 Code](https://github.com/pingdotgg/t3code)'s
cached copy if that is recent, and otherwise runs `agy usage --json`, which renews the
sign-in. That run is the only heavy step (around 200 MB for a few seconds) and happens
at most once every 15 minutes.

If a live check fails, the widget shows the last numbers it has, or T3 Code's copy.
The provider name turns amber and hovering over the widget explains why.

Things to know before you use it:

- Both usage endpoints are **undocumented** and may change or stop working. The widget
  identifies itself as Claude Code and as Antigravity when calling them.
- Your tokens are only read, and are only sent to Anthropic and Google respectively.
  The widget never refreshes or rewrites them.
- The Antigravity bars show the first model group reported (Gemini). Other groups are
  listed in the tooltip.

## Settings

Stored in `%APPDATA%\UsageWidget\config.json`. `refreshMinutes` accepts any value of 1
or more; restart the widget after editing the file.

## Disclaimer

An unofficial project, not affiliated with or endorsed by Anthropic, Google or T3 Code.

## License

[MIT](LICENSE)
