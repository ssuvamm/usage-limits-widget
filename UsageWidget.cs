// Always-on-top widget showing Claude and Antigravity usage limits.
// Build with build.ps1 (uses the C# 5 compiler that ships with Windows).
using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Threading;
using Microsoft.Win32;
using Drawing = System.Drawing;
using Forms = System.Windows.Forms;

namespace UsageWidget
{
    class Limit
    {
        public double Left;            // percent remaining, 0-100
        public DateTime? ResetsAt;     // UTC
        public TimeSpan Duration;
    }

    class Provider
    {
        public string Name;
        public Limit Session;
        public Limit Weekly;
        public DateTime CheckedAt;     // UTC
        public string Problem;         // null when the data was fetched live
        public List<string> Extra = new List<string>();
    }

    static class Json
    {
        public static IDictionary Parse(string text)
        {
            var parser = new JavaScriptSerializer { MaxJsonLength = int.MaxValue };
            return (IDictionary)parser.DeserializeObject(text);
        }

        public static object Get(object node, params string[] path)
        {
            foreach (var key in path)
            {
                var map = node as IDictionary;
                if (map == null || !map.Contains(key)) return null;
                node = map[key];
            }
            return node;
        }

        public static IEnumerable List(object node)
        {
            return node as object[] ?? new object[0];
        }

        public static double Number(object node)
        {
            return Convert.ToDouble(node, CultureInfo.InvariantCulture);
        }

        public static DateTime? Time(object node)
        {
            var text = node as string;
            if (string.IsNullOrEmpty(text)) return null;
            return DateTimeOffset.Parse(text, CultureInfo.InvariantCulture).UtcDateTime;
        }
    }

    // Live data comes from the provider itself. If that fails, the copy T3 Code
    // keeps in ~/.t3/caches is shown instead, flagged with the reason.
    static class Sources
    {
        static readonly string Home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        static readonly TimeSpan FiveHours = TimeSpan.FromHours(5);
        static readonly TimeSpan Week = TimeSpan.FromDays(7);

        public static Provider Claude()
        {
            try { return ClaudeLive(); }
            catch (Exception error) { return FromT3Cache("Claude", "claudeAgent.json", error.Message); }
        }

        public static Provider Antigravity()
        {
            try { return AntigravityLive(); }
            catch (Exception error) { return FromT3Cache("Antigravity", "antigravity.json", error.Message); }
        }

        // Reads the Claude Code login but never refreshes it: rotating the refresh
        // token here would sign Claude Code out.
        static Provider ClaudeLive()
        {
            var folder = Environment.GetEnvironmentVariable("CLAUDE_CONFIG_DIR") ?? Path.Combine(Home, ".claude");
            var login = Json.Get(Json.Parse(File.ReadAllText(Path.Combine(folder, ".credentials.json"))), "claudeAiOauth");
            var expires = new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc)
                .AddMilliseconds(Json.Number(Json.Get(login, "expiresAt")));
            if (expires <= DateTime.UtcNow)
                throw new InvalidOperationException("Claude sign-in expired. Use Claude Code once to renew it.");

            var request = (HttpWebRequest)WebRequest.Create("https://api.anthropic.com/api/oauth/usage");
            request.Timeout = 15000;
            request.UserAgent = "claude-code/2.1.273";
            request.Headers["Authorization"] = "Bearer " + (string)Json.Get(login, "accessToken");
            request.Headers["anthropic-beta"] = "oauth-2025-04-20";

            IDictionary body;
            using (var response = request.GetResponse())
            using (var reader = new StreamReader(response.GetResponseStream()))
                body = Json.Parse(reader.ReadToEnd());

            var result = new Provider { Name = "Claude", CheckedAt = DateTime.UtcNow };
            result.Session = ClaudeWindow(Json.Get(body, "five_hour"), FiveHours);
            result.Weekly = ClaudeWindow(Json.Get(body, "seven_day"), Week);
            if (result.Session == null && result.Weekly == null)
                throw new InvalidDataException("Claude returned no limit data.");

            foreach (var item in Json.List(Json.Get(body, "limits")))
            {
                var model = Json.Get(item, "scope", "model", "display_name") as string;
                if (model != null)
                    result.Extra.Add("Weekly " + model + ": " + Math.Round(100 - Json.Number(Json.Get(item, "percent"))) + "% left");
            }
            return result;
        }

        static Limit ClaudeWindow(object node, TimeSpan duration)
        {
            var used = Json.Get(node, "utilization");
            if (used == null) return null;
            return new Limit
            {
                Left = 100 - Json.Number(used),
                ResetsAt = Json.Time(Json.Get(node, "resets_at")),
                Duration = duration
            };
        }

        static Provider AntigravityLive()
        {
            var exe = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), @"agy\bin\agy.exe");
            if (!File.Exists(exe)) exe = "agy.exe";
            var log = Path.Combine(Path.GetTempPath(), "usage-widget-agy.log");
            var start = new ProcessStartInfo(exe, "--log-file \"" + log + "\" usage --json")
            {
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardInput = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8
            };
            start.EnvironmentVariables["AGY_CLI_DISABLE_AUTO_UPDATE"] = "true";

            string output;
            using (var process = Process.Start(start))
            {
                process.StandardInput.Close();
                var stdout = process.StandardOutput.ReadToEndAsync();
                var stderr = process.StandardError.ReadToEndAsync();
                if (!process.WaitForExit(60000))
                {
                    process.Kill();
                    throw new TimeoutException("agy did not answer within 60 seconds.");
                }
                output = stdout.Result;
                if (process.ExitCode != 0)
                    throw new InvalidOperationException("agy failed: " + stderr.Result.Trim());
            }
            return ParseAntigravity(Json.Parse(output));
        }

        static Provider ParseAntigravity(IDictionary body)
        {
            var result = new Provider { Name = "Antigravity", CheckedAt = DateTime.UtcNow };
            foreach (var group in Json.List(Json.Get(body, "command", "data", "groups")))
            {
                var groupName = Json.Get(group, "name") as string;
                Limit session = null, weekly = null;
                foreach (var bucket in Json.List(Json.Get(group, "buckets")))
                {
                    var fraction = Json.Get(bucket, "remaining_fraction");
                    if (fraction == null) continue;
                    var window = Json.Get(bucket, "window") as string;
                    var limit = new Limit
                    {
                        Left = Json.Number(fraction) * 100,
                        ResetsAt = Json.Time(Json.Get(bucket, "reset_time")),
                        Duration = window == "weekly" ? Week : FiveHours
                    };
                    if (window == "5h") session = limit;
                    else if (window == "weekly") weekly = limit;
                }
                // The first group (Gemini) gets the bars; any others go in the tooltip.
                if (result.Session == null && result.Weekly == null)
                {
                    result.Session = session;
                    result.Weekly = weekly;
                }
                else
                {
                    if (session != null) result.Extra.Add(groupName + " session: " + Math.Round(session.Left) + "% left");
                    if (weekly != null) result.Extra.Add(groupName + " weekly: " + Math.Round(weekly.Left) + "% left");
                }
            }
            if (result.Session == null && result.Weekly == null)
                throw new InvalidDataException("agy returned no quota data. Check that agy is signed in.");
            return result;
        }

        static Provider FromT3Cache(string name, string file, string problem)
        {
            var result = new Provider { Name = name, Problem = problem };
            try
            {
                var path = Path.Combine(Home, ".t3", "caches", file);
                var limits = Json.Get(Json.Parse(File.ReadAllText(path)), "usageLimits");
                result.CheckedAt = Json.Time(Json.Get(limits, "checkedAt")) ?? DateTime.MinValue;
                foreach (var window in Json.List(Json.Get(limits, "windows")))
                {
                    var resets = Json.Time(Json.Get(window, "resetsAt"));
                    // A window that already reset says nothing about the current one.
                    if (resets < DateTime.UtcNow) continue;
                    var limit = new Limit
                    {
                        Left = 100 - Json.Number(Json.Get(window, "usedPercent")),
                        ResetsAt = resets,
                        Duration = TimeSpan.FromMinutes(Json.Number(Json.Get(window, "windowDurationMins")))
                    };
                    var kind = Json.Get(window, "kind") as string;
                    if (kind == "session" && result.Session == null) result.Session = limit;
                    else if (kind == "weekly" && result.Weekly == null) result.Weekly = limit;
                }
            }
            catch (Exception error)
            {
                result.Problem = problem + " (no T3 Code copy either: " + error.Message + ")";
            }
            return result;
        }
    }

    class Settings
    {
        public double RefreshMinutes = 5;
        public int? X;
        public int? Y;
        public double BarWidth = DefaultBarWidth;
        public double BarHeight = DefaultBarHeight;

        public const double DefaultBarWidth = 120, DefaultBarHeight = 16;

        public static double ClampWidth(double width) { return Math.Max(60, Math.Min(400, width)); }
        public static double ClampHeight(double height) { return Math.Max(12, Math.Min(24, height)); }

        static readonly string Folder = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "UsageWidget");
        static readonly string FilePath = Path.Combine(Folder, "config.json");

        public static Settings Load()
        {
            var settings = new Settings();
            if (!File.Exists(FilePath)) return settings;
            try
            {
                var map = Json.Parse(File.ReadAllText(FilePath));
                if (map.Contains("refreshMinutes")) settings.RefreshMinutes = Math.Max(1, Json.Number(map["refreshMinutes"]));
                if (map.Contains("x") && map["x"] != null) settings.X = Convert.ToInt32(map["x"]);
                if (map.Contains("y") && map["y"] != null) settings.Y = Convert.ToInt32(map["y"]);
                if (map.Contains("barWidth")) settings.BarWidth = ClampWidth(Json.Number(map["barWidth"]));
                if (map.Contains("barHeight")) settings.BarHeight = ClampHeight(Json.Number(map["barHeight"]));
            }
            catch (Exception error)
            {
                MessageBox.Show("Could not read " + FilePath + ", using defaults.\n\n" + error.Message, "Usage Widget");
            }
            return settings;
        }

        public void Save()
        {
            Directory.CreateDirectory(Folder);
            var map = new Dictionary<string, object>
            {
                { "refreshMinutes", RefreshMinutes }, { "x", X }, { "y", Y },
                { "barWidth", BarWidth }, { "barHeight", BarHeight }
            };
            File.WriteAllText(FilePath, new JavaScriptSerializer().Serialize(map));
        }
    }

    static class Native
    {
        [StructLayout(LayoutKind.Sequential)]
        public struct Rect { public int Left, Top, Right, Bottom; }

        [StructLayout(LayoutKind.Sequential)]
        public struct Point { public int X, Y; }

        [DllImport("user32.dll")] public static extern IntPtr FindWindow(string className, string title);
        [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr window, out Rect rect);
        [DllImport("user32.dll")] public static extern bool GetCursorPos(out Point point);
        [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr window);
        [DllImport("user32.dll")] public static extern bool DestroyIcon(IntPtr icon);
        [DllImport("user32.dll")] public static extern short GetAsyncKeyState(int key);
        [DllImport("user32.dll")] public static extern IntPtr WindowFromPoint(Point point);
        [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr window, out int processId);
        [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr window, int index);
        [DllImport("user32.dll")] public static extern int SetWindowLong(IntPtr window, int index, int value);
        [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int cx, int cy, uint flags);
        [DllImport("user32.dll")] public static extern IntPtr MonitorFromRect(ref Rect rect, uint flags);
    }

    class Widget : Window
    {
        const string RunKey = @"Software\Microsoft\Windows\CurrentVersion\Run";

        static readonly Brush Panel = Solid("#F217212B");
        static readonly Brush Edge = Solid("#FF2C3B4A");
        static readonly Brush Text = Solid("#FFF2F5F8");
        static readonly Brush Muted = Solid("#FF9AA7B4");
        static readonly Brush Warn = Solid("#FFF0B44C");
        static readonly Brush ClaudeFill = Solid("#FF7A5750");
        static readonly Brush AntigravityFill = Solid("#FF565D8C");
        static readonly Brush Hatch = MakeHatch();

        readonly Settings settings = Settings.Load();
        readonly Border root = new Border();
        readonly Border rowsHost = new Border();
        double resizeCursorX, resizeStartWidth;
        readonly RotateTransform spin = new RotateTransform();
        readonly Forms.NotifyIcon tray;
        readonly ContextMenu menu;
        readonly Provider[] providers = { new Provider { Name = "Claude" }, new Provider { Name = "Antigravity" } };
        IntPtr handle;
        DateTime lastRefresh = DateTime.MinValue;
        bool refreshing;
        bool dragging;
        Native.Point dragCursor;
        Native.Rect dragWindow;

        public Widget()
        {
            Title = "Usage Widget";
            WindowStyle = WindowStyle.None;
            ResizeMode = ResizeMode.NoResize;
            AllowsTransparency = true;
            Background = Brushes.Transparent;
            ShowInTaskbar = false;
            ShowActivated = false;
            Topmost = true;
            SizeToContent = SizeToContent.WidthAndHeight;
            FontFamily = new FontFamily("Segoe UI");

            root.Background = Panel;
            root.BorderBrush = Edge;
            root.BorderThickness = new Thickness(1);
            root.CornerRadius = new CornerRadius(7);
            root.Padding = new Thickness(8, 2, 0, 2);
            var panel = new StackPanel { Orientation = Orientation.Horizontal };
            panel.Children.Add(rowsHost);
            panel.Children.Add(ResizeGrip());
            root.Child = panel;
            ToolTipService.SetShowDuration(root, 60000);
            menu = BuildMenu();
            var outsideClick = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(30) };
            outsideClick.Tick += delegate { CloseMenuOnOutsideClick(); };
            menu.Opened += delegate { outsideClick.Start(); };
            menu.Closed += delegate { outsideClick.Stop(); };
            tray = TrayIcon();
            Closed += delegate { tray.Dispose(); };
            var layout = new StackPanel { Orientation = Orientation.Horizontal };
            layout.Children.Add(root);
            layout.Children.Add(RefreshButton());
            Content = layout;
            Render();

            MouseWheel += ResizeHeight;
            MouseLeftButtonDown += StartDrag;
            MouseMove += Drag;
            MouseLeftButtonUp += EndDrag;
            MouseRightButtonUp += delegate(object sender, MouseButtonEventArgs args)
            {
                args.Handled = true;
                OpenMenu();
            };
            // Without an explicit start position Windows picks one when the window
            // is shown, which would override Place().
            Left = 0;
            Top = 0;
            SourceInitialized += delegate { HideFromAltTab(); };
            ContentRendered += delegate { Place(); Refresh(); };

            // One slow tick drives both the countdowns and the refresh, so a
            // refresh that fell due during sleep runs right after waking.
            var clock = new DispatcherTimer { Interval = TimeSpan.FromSeconds(10) };
            clock.Tick += delegate
            {
                if (DateTime.UtcNow - lastRefresh >= TimeSpan.FromMinutes(settings.RefreshMinutes)) Refresh();
                Render();
            };
            clock.Start();

            // The taskbar is topmost too and climbs over us when clicked.
            var keepOnTop = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(300) };
            keepOnTop.Tick += delegate
            {
                if (!dragging && !menu.IsOpen && !IsMouseOver) RaiseToTop();
            };
            keepOnTop.Start();

            EventHandler replace = delegate { Dispatcher.BeginInvoke(new Action(Place)); };
            SystemEvents.DisplaySettingsChanged += replace;
            Closed += delegate { SystemEvents.DisplaySettingsChanged -= replace; };
        }

        async void Refresh()
        {
            if (refreshing) return;
            refreshing = true;
            lastRefresh = DateTime.UtcNow;
            var turn = new DoubleAnimation(0, 360, TimeSpan.FromSeconds(1)) { RepeatBehavior = RepeatBehavior.Forever };
            spin.BeginAnimation(RotateTransform.AngleProperty, turn);
            Render();
            try
            {
                var claude = Task.Run(new Func<Provider>(Sources.Claude));
                var antigravity = Task.Run(new Func<Provider>(Sources.Antigravity));
                Apply(0, await claude);
                Render();
                Apply(1, await antigravity);
            }
            finally
            {
                refreshing = false;
                spin.BeginAnimation(RotateTransform.AngleProperty, null);
                Render();
            }
        }

        // Its own small panel beside the bars. Spins while a refresh is running.
        UIElement RefreshButton()
        {
            var icon = new TextBlock
            {
                Text = "\uE72C",
                FontFamily = new FontFamily("Segoe MDL2 Assets"),
                FontSize = 13,
                Foreground = Text,
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
                RenderTransform = spin,
                RenderTransformOrigin = new Point(0.5, 0.5)
            };
            var button = new Border
            {
                Width = 28,
                Margin = new Thickness(4, 0, 0, 0),
                Background = Panel,
                BorderBrush = Edge,
                BorderThickness = new Thickness(1),
                CornerRadius = new CornerRadius(7),
                Cursor = Cursors.Hand,
                ToolTip = "Refresh now",
                Child = icon
            };
            button.MouseEnter += delegate { button.Background = Edge; };
            button.MouseLeave += delegate { button.Background = Panel; };
            // Handled, so pressing the button does not start a drag.
            button.MouseLeftButtonDown += delegate(object sender, MouseButtonEventArgs args) { args.Handled = true; };
            button.MouseLeftButtonUp += delegate { Refresh(); };
            return button;
        }

        // A failed refresh must not replace newer numbers with an older cached copy.
        void Apply(int index, Provider next)
        {
            var current = providers[index];
            if (next.Problem != null && current.CheckedAt > next.CheckedAt)
                current.Problem = next.Problem;
            else
                providers[index] = next;
        }

        void Render()
        {
            // Text follows the bar height, and the fixed columns follow the text.
            FontSize = Math.Round(settings.BarHeight * 0.69);
            var rows = new StackPanel();
            foreach (var provider in providers) rows.Children.Add(Row(provider));
            rowsHost.Child = rows;
            root.ToolTip = Details();
            tray.Text = Summary();
        }

        // Shown when hovering the tray icon; Windows caps it at 63 characters.
        string Summary()
        {
            var lines = new List<string>();
            foreach (var provider in providers)
                lines.Add(provider.Name + " 5h " + Percent(provider.Session) + ", 7d " + Percent(provider.Weekly));
            return string.Join("\n", lines);
        }

        static string Percent(Limit limit)
        {
            return limit == null ? "?" : Math.Round(limit.Left) + "%";
        }

        // Left-click shows or hides the widget, right-click opens the same menu.
        Forms.NotifyIcon TrayIcon()
        {
            Drawing.Icon picture;
            using (var bitmap = new Drawing.Bitmap(32, 32))
            {
                using (var canvas = Drawing.Graphics.FromImage(bitmap))
                using (var back = new Drawing.SolidBrush(Drawing.Color.FromArgb(23, 33, 43)))
                using (var claude = new Drawing.SolidBrush(Drawing.Color.FromArgb(217, 119, 87)))
                using (var antigravity = new Drawing.SolidBrush(Drawing.Color.FromArgb(110, 128, 230)))
                {
                    canvas.FillRectangle(back, 0, 0, 32, 32);
                    canvas.FillRectangle(claude, 3, 6, 19, 8);
                    canvas.FillRectangle(antigravity, 3, 18, 26, 8);
                }
                var raw = bitmap.GetHicon();
                picture = (Drawing.Icon)Drawing.Icon.FromHandle(raw).Clone();
                Native.DestroyIcon(raw);
            }
            var icon = new Forms.NotifyIcon { Icon = picture, Text = "Usage Widget", Visible = true };
            icon.MouseUp += delegate(object sender, Forms.MouseEventArgs args)
            {
                if (args.Button == Forms.MouseButtons.Right) OpenMenu();
                else if (args.Button == Forms.MouseButtons.Left) ToggleShown();
            };
            return icon;
        }

        // Focus gives the menu keyboard control. It has to happen before the menu
        // opens, because focusing afterwards closes it at once.
        void OpenMenu()
        {
            Native.SetForegroundWindow(handle);
            menu.IsOpen = true;
        }

        // Windows does not always grant focus, and without it the menu never
        // hears about clicks elsewhere, so watch the mouse buttons ourselves.
        void CloseMenuOnOutsideClick()
        {
            const int LeftButton = 1, RightButton = 2, MiddleButton = 4;
            if (Native.GetAsyncKeyState(LeftButton) == 0 && Native.GetAsyncKeyState(RightButton) == 0
                && Native.GetAsyncKeyState(MiddleButton) == 0) return;

            Native.Point cursor;
            Native.GetCursorPos(out cursor);
            int owner;
            Native.GetWindowThreadProcessId(Native.WindowFromPoint(cursor), out owner);
            if (owner != Process.GetCurrentProcess().Id) menu.IsOpen = false;
        }

        void ToggleShown()
        {
            if (IsVisible)
            {
                Hide();
                return;
            }
            Show();
            RaiseToTop();
        }

        UIElement Row(Provider provider)
        {
            var fill = provider.Name == "Claude" ? ClaudeFill : AntigravityFill;
            var row = new StackPanel { Orientation = Orientation.Horizontal, Height = settings.BarHeight + 4 };
            var scale = FontSize / 11;
            var name = Label(provider.Name, provider.Problem == null ? Text : Warn);
            name.Width = 68 * scale;
            name.FontWeight = FontWeights.SemiBold;
            row.Children.Add(name);
            row.Children.Add(Label("5h", Muted, 16 * scale));
            row.Children.Add(Bar(provider.Session, fill));
            row.Children.Add(ResetTime(provider.Session, scale));
            row.Children.Add(Label("7d", Muted, 16 * scale, new Thickness(8, 0, 0, 0)));
            row.Children.Add(Bar(provider.Weekly, fill));
            row.Children.Add(ResetTime(provider.Weekly, scale));
            return row;
        }

        static UIElement ResetTime(Limit limit, double scale)
        {
            var text = limit == null || limit.ResetsAt == null ? "" : "↻ " + Countdown(limit.ResetsAt.Value);
            return Label(text, Muted, 55 * scale, new Thickness(4, 0, 0, 0));
        }

        // Dragging it changes both bar widths, so each takes half the movement.
        UIElement ResizeGrip()
        {
            var grip = new Border
            {
                Width = 8,
                Background = Brushes.Transparent,
                Cursor = Cursors.SizeWE,
                ToolTip = "Drag to resize the bars",
                Child = new Border { Width = 2, Height = 18, Background = Edge, CornerRadius = new CornerRadius(1) }
            };
            grip.MouseLeftButtonDown += delegate(object sender, MouseButtonEventArgs args)
            {
                args.Handled = true;
                Native.Point cursor;
                Native.GetCursorPos(out cursor);
                resizeCursorX = cursor.X;
                resizeStartWidth = settings.BarWidth;
                grip.CaptureMouse();
            };
            grip.MouseMove += delegate
            {
                if (!grip.IsMouseCaptured) return;
                Native.Point cursor;
                Native.GetCursorPos(out cursor);
                var scale = PresentationSource.FromVisual(this).CompositionTarget.TransformToDevice.M11;
                var width = Settings.ClampWidth(resizeStartWidth + (cursor.X - resizeCursorX) / scale / 2);
                if (width == settings.BarWidth) return;
                settings.BarWidth = width;
                Render();
            };
            grip.MouseLeftButtonUp += delegate(object sender, MouseButtonEventArgs args)
            {
                if (!grip.IsMouseCaptured) return;
                args.Handled = true;
                grip.ReleaseMouseCapture();
                settings.Save();
            };
            return grip;
        }

        // Ctrl+scroll. The bottom edge stays put so a taller widget grows upwards.
        void ResizeHeight(object sender, MouseWheelEventArgs args)
        {
            const int ControlKey = 0x11;
            // Read from the keyboard itself: the widget usually has no focus.
            if ((Native.GetAsyncKeyState(ControlKey) & 0x8000) == 0) return;
            var height = Settings.ClampHeight(settings.BarHeight + Math.Sign(args.Delta));
            if (height == settings.BarHeight) return;

            Native.Rect before, after;
            Native.GetWindowRect(handle, out before);
            settings.BarHeight = height;
            Render();
            UpdateLayout();
            Native.GetWindowRect(handle, out after);
            MoveTo(before.Left, before.Bottom - (after.Bottom - after.Top));
            if (settings.Y != null) settings.Y = before.Bottom - (after.Bottom - after.Top);
            settings.Save();
        }

        static TextBlock Label(string text, Brush color, double width = double.NaN, Thickness margin = new Thickness())
        {
            return new TextBlock
            {
                Text = text,
                Foreground = color,
                Width = width,
                Margin = margin,
                VerticalAlignment = VerticalAlignment.Center
            };
        }

        UIElement Bar(Limit limit, Brush fill)
        {
            var width = settings.BarWidth;
            var bar = new Grid { Width = width, Height = settings.BarHeight, VerticalAlignment = VerticalAlignment.Center };
            bar.Children.Add(new Border { Background = Hatch, CornerRadius = new CornerRadius(3) });
            if (limit == null)
            {
                bar.Children.Add(Label(refreshing ? "loading…" : "no data", Muted, double.NaN, new Thickness(5, 0, 0, 0)));
                return bar;
            }

            var left = Math.Max(0, Math.Min(100, limit.Left));
            bar.Children.Add(new Border
            {
                Background = fill,
                CornerRadius = new CornerRadius(3),
                Width = width * left / 100,
                HorizontalAlignment = HorizontalAlignment.Left
            });

            // White tick: share of the window's time still to run. A fill that
            // ends left of it means the limit is being used faster than it lasts.
            if (limit.ResetsAt != null)
            {
                var time = (limit.ResetsAt.Value - DateTime.UtcNow).TotalSeconds / limit.Duration.TotalSeconds;
                time = Math.Max(0, Math.Min(1, time));
                bar.Children.Add(new Border
                {
                    Background = Text,
                    Width = 2,
                    HorizontalAlignment = HorizontalAlignment.Left,
                    Margin = new Thickness((width - 2) * time, 0, 0, 0)
                });
            }

            var percent = Label(Math.Round(left) + "%", Text, double.NaN, new Thickness(5, 0, 0, 0));
            percent.FontWeight = FontWeights.Bold;
            bar.Children.Add(percent);
            return bar;
        }

        static string Countdown(DateTime resetsAt)
        {
            var span = resetsAt - DateTime.UtcNow;
            if (span <= TimeSpan.Zero) return "now";
            if (span.TotalDays >= 1) return span.Days + "d " + span.Hours + "h";
            if (span.TotalHours >= 1) return span.Hours + "h " + span.Minutes + "m";
            return Math.Max(1, span.Minutes) + "m";
        }

        string Details()
        {
            var text = new StringBuilder();
            foreach (var provider in providers)
            {
                text.AppendLine(provider.Name);
                Describe(text, "  Session", provider.Session);
                Describe(text, "  Weekly", provider.Weekly);
                foreach (var line in provider.Extra) text.AppendLine("  " + line);
                if (provider.CheckedAt > DateTime.MinValue)
                    text.AppendLine("  Checked " + provider.CheckedAt.ToLocalTime().ToString("ddd HH:mm"));
                if (provider.Problem != null)
                    text.AppendLine("  Not live: " + provider.Problem);
            }
            text.Append("Drag to move · right edge to resize · Ctrl+scroll for height · right-click for options");
            return text.ToString();
        }

        static void Describe(StringBuilder text, string label, Limit limit)
        {
            if (limit == null) return;
            text.Append(label + ": " + Math.Round(limit.Left) + "% left");
            if (limit.ResetsAt != null) text.Append(", resets " + limit.ResetsAt.Value.ToLocalTime().ToString("ddd d MMM HH:mm"));
            text.AppendLine();
        }

        ContextMenu BuildMenu()
        {
            var menu = new ContextMenu();
            menu.Items.Add(Item("Refresh now", Refresh));

            var every = new MenuItem { Header = "Refresh every" };
            foreach (var option in new double[] { 1, 2, 5, 10, 15, 30 })
            {
                var minutes = option;
                var item = Item(minutes + " min", delegate { settings.RefreshMinutes = minutes; settings.Save(); });
                item.Tag = minutes;
                every.Items.Add(item);
            }
            menu.Items.Add(every);

            var shown = Item("Show widget", ToggleShown);
            menu.Items.Add(shown);
            var startup = Item("Start with Windows", ToggleStartup);
            menu.Items.Add(startup);
            menu.Items.Add(Item("Reset position and size", delegate
            {
                settings.X = null;
                settings.Y = null;
                settings.BarWidth = Settings.DefaultBarWidth;
                settings.BarHeight = Settings.DefaultBarHeight;
                settings.Save();
                Render();
                UpdateLayout();
                Place();
            }));
            menu.Items.Add(new Separator());
            menu.Items.Add(Item("Exit", Close));

            menu.Opened += delegate
            {
                shown.IsChecked = IsVisible;
                foreach (MenuItem item in every.Items) item.IsChecked = (double)item.Tag == settings.RefreshMinutes;
                using (var key = Registry.CurrentUser.OpenSubKey(RunKey))
                    startup.IsChecked = key != null && key.GetValue("UsageWidget") != null;
            };
            return menu;
        }

        static MenuItem Item(string header, Action action)
        {
            var item = new MenuItem { Header = header };
            item.Click += delegate { action(); };
            return item;
        }

        static void ToggleStartup()
        {
            using (var key = Registry.CurrentUser.CreateSubKey(RunKey))
            {
                if (key.GetValue("UsageWidget") != null) key.DeleteValue("UsageWidget");
                else key.SetValue("UsageWidget", "\"" + Process.GetCurrentProcess().MainModule.FileName + "\"");
            }
        }

        void HideFromAltTab()
        {
            const int ExStyle = -20, ToolWindow = 0x80, NoActivate = 0x08000000;
            handle = new WindowInteropHelper(this).Handle;
            Native.SetWindowLong(handle, ExStyle, Native.GetWindowLong(handle, ExStyle) | ToolWindow | NoActivate);
        }

        // Positions are physical pixels, so they survive display scaling.
        void MoveTo(int x, int y)
        {
            const uint NoSize = 0x1, NoZOrder = 0x4, NoActivate = 0x10;
            Native.SetWindowPos(handle, IntPtr.Zero, x, y, 0, 0, NoSize | NoZOrder | NoActivate);
        }

        void RaiseToTop()
        {
            const uint NoSize = 0x1, NoMove = 0x2, NoActivate = 0x10;
            Native.SetWindowPos(handle, new IntPtr(-1), 0, 0, 0, 0, NoSize | NoMove | NoActivate);
        }

        // Saved spot if it is still on a screen, otherwise the left end of the taskbar.
        void Place()
        {
            Native.Rect own;
            Native.GetWindowRect(handle, out own);
            int width = own.Right - own.Left, height = own.Bottom - own.Top;

            if (settings.X != null && settings.Y != null)
            {
                var saved = new Native.Rect
                {
                    Left = settings.X.Value,
                    Top = settings.Y.Value,
                    Right = settings.X.Value + width,
                    Bottom = settings.Y.Value + height
                };
                if (Native.MonitorFromRect(ref saved, 0) != IntPtr.Zero)
                {
                    MoveTo(saved.Left, saved.Top);
                    return;
                }
            }

            Native.Rect taskbar;
            if (Native.GetWindowRect(Native.FindWindow("Shell_TrayWnd", null), out taskbar))
                MoveTo(taskbar.Left + 6, Math.Min(taskbar.Bottom - height, taskbar.Top + (taskbar.Bottom - taskbar.Top - height) / 2));
        }

        void StartDrag(object sender, MouseButtonEventArgs args)
        {
            if (args.ClickCount == 2)
            {
                Refresh();
                return;
            }
            Native.GetCursorPos(out dragCursor);
            Native.GetWindowRect(handle, out dragWindow);
            dragging = CaptureMouse();
        }

        void Drag(object sender, MouseEventArgs args)
        {
            if (!dragging) return;
            Native.Point cursor;
            Native.GetCursorPos(out cursor);
            MoveTo(dragWindow.Left + cursor.X - dragCursor.X, dragWindow.Top + cursor.Y - dragCursor.Y);
        }

        void EndDrag(object sender, MouseButtonEventArgs args)
        {
            if (!dragging) return;
            dragging = false;
            ReleaseMouseCapture();
            Native.Rect now;
            Native.GetWindowRect(handle, out now);
            if (now.Left == dragWindow.Left && now.Top == dragWindow.Top) return;
            settings.X = now.Left;
            settings.Y = now.Top;
            settings.Save();
        }

        static Brush Solid(string color)
        {
            var brush = new SolidColorBrush((Color)ColorConverter.ConvertFromString(color));
            brush.Freeze();
            return brush;
        }

        static Brush MakeHatch()
        {
            var drawing = new DrawingGroup();
            drawing.Children.Add(new GeometryDrawing(Solid("#FF223040"), null, new RectangleGeometry(new Rect(0, 0, 6, 6))));
            drawing.Children.Add(new GeometryDrawing(null, new Pen(Solid("#FF34465A"), 1), Geometry.Parse("M0,6 L6,0")));
            var brush = new DrawingBrush(drawing)
            {
                TileMode = TileMode.Tile,
                Viewport = new Rect(0, 0, 6, 6),
                ViewportUnits = BrushMappingMode.Absolute
            };
            brush.Freeze();
            return brush;
        }

        [STAThread]
        static void Main()
        {
            bool first;
            using (new Mutex(true, "Local\\UsageWidget", out first))
            {
                if (!first) return;
                ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
                new Application().Run(new Widget());
            }
        }
    }
}
