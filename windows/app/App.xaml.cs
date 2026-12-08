using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Windows;
using Pero.Core;
using WinForms = System.Windows.Forms;

namespace Pero
{
    public partial class App : Application
    {
        public static Settings Settings { get; private set; } = null!;
        public static Engine Engine { get; private set; } = null!;
        public static readonly List<string> LogLines = new();
        public static event Action<string>? LogAdded;

        MainWindow? window;
        WinForms.NotifyIcon? tray;
        Mutex? single;
        EventWaitHandle? showSignal;
        int lastPath = -1;

        protected override void OnStartup(StartupEventArgs e)
        {
            base.OnStartup(e);
            var args = e.Args;
            int shot = Array.IndexOf(args, "--shot");

            if (shot < 0)
            {
                single = new Mutex(true, "PeroAppSingleton", out bool first);
                showSignal = new EventWaitHandle(false, EventResetMode.AutoReset, "PeroAppShow");
                if (!first) { showSignal.Set(); Shutdown(); return; } // already running: bring it up
                new Thread(() => { while (showSignal.WaitOne()) Dispatcher.BeginInvoke(ShowWindow); }) { IsBackground = true }.Start();
            }

            Settings = new Settings();
            Engine = new Engine();
            Engine.Log += s => { LogLines.Add(s); if (LogLines.Count > 500) LogLines.RemoveRange(0, 100); LogAdded?.Invoke(s); };
            Settings.Saved += () => Engine.Reload();

            if (shot >= 0) // headless page screenshots for docs/tests
            {
                var w = new MainWindow();
                w.RenderPages(args.Length > shot + 1 ? args[shot + 1] : "shots");
                Shutdown();
                return;
            }

            Engine.Start();
            SetupTray();
            Engine.StatusChanged += OnStatus;
            bool firstRun = !System.IO.File.Exists(Settings.FilePath);
            if (firstRun) Settings.Save();
            if (!args.Contains("--tray") || firstRun) ShowWindow();
        }

        void ShowWindow()
        {
            window ??= new MainWindow();
            window.Show();
            if (window.WindowState == WindowState.Minimized) window.WindowState = WindowState.Normal;
            window.Activate();
        }

        void SetupTray()
        {
            var iconStream = GetResourceStream(new Uri("pack://application:,,,/pero.ico"))?.Stream;
            tray = new WinForms.NotifyIcon
            {
                Icon = iconStream != null ? new System.Drawing.Icon(iconStream) : System.Drawing.SystemIcons.Application,
                Text = "Pero — starting", Visible = true,
            };
            tray.MouseClick += (_, ev) => { if (ev.Button == WinForms.MouseButtons.Left) ShowWindow(); };
            var menu = new WinForms.ContextMenuStrip { ShowImageMargin = false, RenderMode = WinForms.ToolStripRenderMode.System };
            var status = new WinForms.ToolStripMenuItem("Starting…") { Enabled = false };
            menu.Items.Add(status);
            menu.Items.Add(new WinForms.ToolStripSeparator());
            menu.Items.Add("Open Pero", null, (_, _) => ShowWindow());
            var hover = new WinForms.ToolStripMenuItem("Hover");
            string[] modes = { "Ghost (cursor stays)", "Real pen hover", "Off" };
            for (int i = 0; i < modes.Length; i++) { int m = i; hover.DropDownItems.Add(new WinForms.ToolStripMenuItem(modes[i], null, (_, _) => Settings.SetInt("hoverMode", m))); }
            menu.Items.Add(hover);
            var fingers = new WinForms.ToolStripMenuItem("Fingers");
            string[] fm = { "Off", "Gestures", "Touchscreen", "Trackpad" };
            for (int i = 0; i < fm.Length; i++) { int m = i; fingers.DropDownItems.Add(new WinForms.ToolStripMenuItem(fm[i], null, (_, _) => Settings.SetInt("fingerMode", m))); }
            menu.Items.Add(fingers);
            menu.Items.Add("Toggle eraser", null, (_, _) => Engine.Send("eraser"));
            menu.Items.Add(new WinForms.ToolStripSeparator());
            menu.Items.Add("Quit Pero", null, (_, _) => Quit());
            menu.Opening += (_, _) =>
            {
                var s = Engine.Status;
                status.Text = !s.EngineUp ? "Engine starting…" : s.Connected ? $"{s.Peer} · {s.PathName} · {s.Rtt:0.0} ms" : "Waiting for iPad";
                int hm = Settings.Int("hoverMode", 0), f = Settings.Int("fingerMode", 1);
                for (int i = 0; i < hover.DropDownItems.Count; i++) ((WinForms.ToolStripMenuItem)hover.DropDownItems[i]).Checked = i == hm;
                for (int i = 0; i < fingers.DropDownItems.Count; i++) ((WinForms.ToolStripMenuItem)fingers.DropDownItems[i]).Checked = i == f;
            };
            tray.ContextMenuStrip = menu;
        }

        void OnStatus()
        {
            if (tray == null) return;
            var s = Engine.Status;
            if (s.EngineUp && !s.UsbService && s.UsbCable > 0 && Settings.Bool("useUsb", true) && AppleUsb.Installed) AppleUsb.Kick();
            var text = !s.EngineUp ? "Pero — engine starting" : s.Connected ? $"Pero — {s.Peer} · {s.PathName} · {s.Rtt:0.0} ms" : "Pero — waiting for iPad";
            tray.Text = text.Length > 63 ? text[..63] : text;
            int path = s.Connected ? s.Path : 0;
            if (path != lastPath)
            {
                if (path > 0 && lastPath == 0) tray.ShowBalloonTip(2500, "Pero", $"{s.Peer} connected via {s.PathName}", WinForms.ToolTipIcon.None);
                lastPath = path;
            }
        }

        void Quit()
        {
            if (tray != null) { tray.Visible = false; tray.Dispose(); }
            Engine.Dispose();
            Shutdown();
        }

        protected override void OnExit(ExitEventArgs e)
        {
            if (tray != null) { tray.Visible = false; tray.Dispose(); }
            Engine?.Dispose();
            base.OnExit(e);
        }
    }
}
