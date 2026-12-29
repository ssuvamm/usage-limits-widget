# Usage Limits Widget

A small always-on-top Windows widget that shows how much of your **Claude** and
**Antigravity** usage limits is left, and when each one resets. It sits on the
taskbar by default and can be dragged anywhere.

![The widget on the taskbar](screenshot.png)

## Features

- Session (5 hour) and weekly limits, with a countdown to each reset
- A white mark on each bar showing how much of the time window is left
- Refreshes every 5 minutes (1 to 30 from the menu), or on demand with the refresh button
- Drag to move, drag the right edge to widen the bars, Ctrl+scroll to change their height
- Tray icon: left-click to hide or show, right-click for options
- Optional **Start with Windows**

## Requirements

- Windows 10 or 11 with .NET Framework 4.8 (included with Windows)
- For Claude limits: [Claude Code](https://claude.com/claude-code), signed in with a subscription
- For Antigravity limits: the `agy` command line tool, signed in

No SDK or packages are needed. The build uses the C# compiler that ships with Windows.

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
| Claude | `https://api.anthropic.com/api/oauth/usage`, using the Claude Code sign-in in `~/.claude/.credentials.json` |
| Antigravity | `agy usage --json` |

If a live check fails and [T3 Code](https://github.com/pingdotgg/t3code) is
installed, the widget shows T3 Code's cached copy. The provider name turns amber and
hovering over the widget explains why.

Things to know before you use it:

- The Claude usage endpoint is **undocumented** and may change or stop working. The
  widget sends a Claude Code user agent when calling it.
- Your Claude token is only read, and is only sent to `api.anthropic.com`. The widget
  never refreshes or rewrites it. When it expires, using Claude Code renews it.
- The Antigravity bars show the first model group reported (Gemini). Other groups are
  listed in the tooltip.

## Settings

Stored in `%APPDATA%\UsageWidget\config.json`. `refreshMinutes` accepts any value of 1
or more; restart the widget after editing the file.

## Disclaimer

An unofficial project, not affiliated with or endorsed by Anthropic, Google or T3 Code.

## License

[MIT](LICENSE)
