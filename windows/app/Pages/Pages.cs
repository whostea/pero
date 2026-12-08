using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using Pero.Controls;
using Pero.Core;
using static Pero.Controls.UI;

namespace Pero.Pages
{
    public interface IPage : IDisposable { UIElement View { get; } void Tick(); }

    abstract class PageBase : IPage
    {
        protected static Settings S => App.Settings;
        protected static Engine E => App.Engine;
        public UIElement View { get; protected set; } = new Grid();
        public virtual void Tick() { }
        readonly List<Action> cleanup = new();
        /// subscribe to engine status for the lifetime of the page
        protected void OnStatus(Action a) { E.StatusChanged += a; cleanup.Add(() => E.StatusChanged -= a); a(); }
        protected void OnLog(Action<string> a) { App.LogAdded += a; cleanup.Add(() => App.LogAdded -= a); }
        public void Dispose() { foreach (var c in cleanup) c(); cleanup.Clear(); }
        protected static void Open(string url) { try { Process.Start(new ProcessStartInfo(url) { UseShellExecute = true }); } catch { } }
    }

    // ------------------------------------------------------------------ Overview
    sealed class OverviewPage : PageBase
    {
        readonly TextBlock title = Text("", 22, weight: FontWeights.SemiBold), sub = Text("", 13, "TextDim"), rtt = Text("—", 34, weight: FontWeights.Light);
        readonly Border pill = new();
        readonly Sparkline spark = new() { Width = 260 };
        readonly PenView penView = new();
        readonly TextBlock stats = Text("", 12.5, "TextDim");
        readonly StackPanel help = new();
        long lastSpark;

        public OverviewPage()
        {
            var left = new StackPanel();
            left.Children.Add(HStack(10, title, pill));
            left.Children.Add(sub);
            left.Children.Add(help);
            var right = new StackPanel { HorizontalAlignment = HorizontalAlignment.Right };
            right.Children.Add(HStack(6, rtt, Text("ms", 14, "TextDim")));
            right.Children.Add(spark);
            right.Children.Add(Text("network round trip", 11.5, "TextFaint"));
            var hero = new Grid();
            hero.ColumnDefinitions.Add(new ColumnDefinition()); hero.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            hero.Children.Add(left); Grid.SetColumn(right, 1); hero.Children.Add(right);

            var penGrid = new Grid();
            penGrid.ColumnDefinitions.Add(new ColumnDefinition()); penGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(200) });
            penGrid.Children.Add(penView);
            var side = new StackPanel { Margin = new Thickness(16, 0, 0, 0) };
            side.Children.Add(stats);
            Grid.SetColumn(side, 1); penGrid.Children.Add(side);

            View = Page("Overview", "Draw on the iPad — everything you do shows up here live.",
                Card(null, hero),
                Card("Live pen", "Position on the mapped screen, hover distance, pressure after your curve, tilt.", penGrid),
                Card("Quick settings",
                    Row("Hover", "Ghost keeps your mouse cursor where it is; Real pen moves it like a Wacom pen.",
                        Segmented(new[] { "Ghost", "Real pen", "Off" }, () => S.Int("hoverMode", 0), i => S.SetInt("hoverMode", i))),
                    Row("Eraser", "Same as the Pencil double-tap by default.", Button("Toggle eraser", () => E.Send("eraser"), icon: "")),
                    Row("Fingers", null, Segmented(new[] { "Off", "Gestures", "Touchscreen", "Trackpad" }, () => S.Int("fingerMode", 1), i => S.SetInt("fingerMode", i)))));
            OnStatus(Refresh);
        }

        void Refresh()
        {
            var s = E.Status;
            help.Children.Clear();
            if (!s.EngineUp) { title.Text = "Engine is starting…"; sub.Text = "If this stays, check About › Log."; pill.Child = null; }
            else if (!s.Connected)
            {
                title.Text = "Waiting for your iPad"; sub.Text = "Open the Pero app on the iPad.";
                SetPill(pill, "Not connected", "Warn");
                help.Margin = new Thickness(0, 12, 0, 0);
                help.Children.Add(Text("• Wi-Fi: iPad and PC on the same network — it connects by itself.", 12.5, "TextDim"));
                help.Children.Add(Text(s.UsbService ? "• USB: plug the iPad in and tap Trust."
                    : s.UsbCable > 0 ? "• USB: your iPad is on the cable, but USB needs the free Apple Devices app (Connection page). Using Wi‑Fi for now."
                    : "• USB: install Apple Devices from the Microsoft Store (Connection page).", 12.5, "TextDim"));
            }
            else
            {
                title.Text = s.Peer; sub.Text = $"Connected via {s.PathName}" + (s.Ip.Length > 0 && s.Path != 1 ? $" · {s.Ip}" : "") + (s.BlenderClients > 0 ? " · Blender Link active" : "");
                SetPill(pill, s.PathName, s.Path == 1 || s.Path == 2 ? "Good" : "Warn");
                if (s.Path != 1 && s.UsbCable > 0 && !s.UsbService)
                {
                    help.Margin = new Thickness(0, 12, 0, 0);
                    help.Children.Add(Text("The iPad is also on the USB cable, but USB needs the free Apple Devices app from the Microsoft Store (Connection page). After installing it, replug the iPad and Pero switches to USB by itself.", 12.5, "Warn"));
                }
            }
            rtt.Text = s.Connected ? s.Rtt.ToString("0.0") : "—";
        }

        public override void Tick()
        {
            var p = E.Pen;
            penView.Update(p);
            stats.Text = $"Pressure  {p.Raw:0.00} → {p.Out:0.00}\nHover     {(p.InRange && !p.Contact ? $"{p.Z * 100:0}%" : "—")}\nTilt      {p.TiltX}°, {p.TiltY}°{(p.InRange && p.TiltEstimated ? " · iPadOS estimate" : "")}\nState     {(p.Contact ? "drawing" : p.InRange ? "hovering" : "away")}{(p.Eraser ? " · eraser" : "")}{(p.InRange && p.Hand ? " · hand on glass" : "")}\nScreen    {p.X}, {p.Y}";
            stats.FontFamily = (FontFamily)Application.Current.Resources["MonoFont"];
            if (Environment.TickCount64 - lastSpark > 250) { lastSpark = Environment.TickCount64; if (E.Status.Connected) spark.Push(E.Status.Rtt); }
        }
    }

    // ------------------------------------------------------------------ Pen
    sealed class PenPage : PageBase
    {
        readonly CurveEditor curve = new();

        public PenPage()
        {
            Load();
            curve.Changed += () => { S.SetNum("curveX1", curve.C1.X); S.SetNum("curveY1", curve.C1.Y); S.SetNum("curveX2", curve.C2.X); S.SetNum("curveY2", curve.C2.Y); };
            var presets = HStack(8,
                Button("Soft", () => Preset(0.10, 0.55, 0.45, 0.95)), Button("Linear", () => Preset(0.25, 0.25, 0.75, 0.75)),
                Button("Firm", () => Preset(0.55, 0.05, 0.90, 0.45)), Button("S-curve", () => Preset(0.45, 0.00, 0.55, 1.00)),
                Button("Light touch", () => Preset(0.02, 0.45, 0.25, 0.95)));
            View = Page("Pen & pressure", "Shape how Apple Pencil pressure feels in your apps. Press lightly and hard on the iPad to see the dot move along the curve.",
                Card("Pressure curve", "Drag the two handles. Left = light touch, right = full press.", curve, new Border { Height = 10 }, presets),
                Card("Range",
                    Row("Minimum output", "Pressure sent for the lightest touch.", Slider(0, 0.9, () => S.Num("pressureMin", 0), v => { S.SetNum("pressureMin", v); curve.Min = v; curve.InvalidateVisual(); })),
                    Row("Maximum output", "Lower it if apps saturate too early.", Slider(0.1, 1, () => S.Num("pressureMax", 1), v => { S.SetNum("pressureMax", v); curve.Max = v; curve.InvalidateVisual(); })),
                    Row("Dead zone", "Ignore pressure below this (resting the pen).", Slider(0, 0.5, () => S.Num("pressureThreshold", 0), v => { S.SetNum("pressureThreshold", v); curve.Threshold = v; curve.InvalidateVisual(); }))),
                Card("Feel",
                    Row("Pressure smoothing", "Evens out jitter. Adds a tiny bit of lag at high values.", Slider(0, 0.9, () => S.Num("pressureSmoothing", 0), v => S.SetNum("pressureSmoothing", v))),
                    Row("Line smoothing", "Stabilizes the stroke position. 0 = lowest latency.", Slider(0, 0.9, () => S.Num("positionSmoothing", 0), v => S.SetNum("positionSmoothing", v))),
                    Row("Tilt", "Send Pencil tilt (used by many brushes).", Toggle(() => S.Bool("tilt", true), b => S.SetBool("tilt", b))),
                    Row("Tilt stabilizer", "Ignores impossible tilt jumps (a finger close to the tip can disturb the Pencil's tilt sensing) and smooths tilt lightly. 0 sends tilt exactly as measured.",
                        Slider(0, 1, () => S.Num("tiltSmoothing", 0.35), v => S.SetNum("tiltSmoothing", v)))));
        }

        void Load()
        {
            curve.C1 = new Point(S.Num("curveX1", .25), S.Num("curveY1", .25)); curve.C2 = new Point(S.Num("curveX2", .75), S.Num("curveY2", .75));
            curve.Min = S.Num("pressureMin", 0); curve.Max = S.Num("pressureMax", 1); curve.Threshold = S.Num("pressureThreshold", 0);
        }
        void Preset(double a, double b, double c, double d) { curve.C1 = new Point(a, b); curve.C2 = new Point(c, d); curve.InvalidateVisual(); S.SetNum("curveX1", a); S.SetNum("curveY1", b); S.SetNum("curveX2", c); S.SetNum("curveY2", d); }

        public override void Tick()
        {
            var p = E.Pen;
            bool live = p.Contact && Environment.TickCount64 - p.Stamp < 400;
            double? r = live ? p.Raw : null, o = live ? p.Out : null;
            if (r != curve.LiveRaw || o != curve.LiveOut) { curve.LiveRaw = r; curve.LiveOut = o; curve.InvalidateVisual(); }
        }
    }

    // ------------------------------------------------------------------ Hover
    sealed class HoverPage : PageBase
    {
        readonly GhostPreview preview = new();
        static readonly (string Name, uint Rgb)[] Colors = { ("White", 0xFFFFFF), ("Sky", 0x5AA0FF), ("Violet", 0xA07BFF), ("Mint", 0x4ADE80), ("Amber", 0xFBBF24), ("Coral", 0xFF7366), ("Pink", 0xFF5FC8) };

        public HoverPage()
        {
            SyncPreview();
            var modes = new StackPanel();
            modes.Children.Add(Segmented(new[] { "Ghost", "Real pen hover", "Off" }, () => S.Int("hoverMode", 0), i => S.SetInt("hoverMode", i)));
            modes.Children.Add(Text("Ghost: a marker follows the Pencil above the screen; your mouse cursor stays exactly where it was. Touching the screen draws as usual.\n" +
                                    "Real pen hover: Windows sees an in-range pen, so apps draw their own brush outline — but the cursor moves.\n" +
                                    "Off: nothing happens until the Pencil touches.", 12.5, "TextDim"));
            ((FrameworkElement)modes.Children[1]).Margin = new Thickness(0, 12, 0, 0);

            var look = new Grid();
            look.ColumnDefinitions.Add(new ColumnDefinition()); look.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var rows = new StackPanel();
            rows.Children.Add(Row("Style", "Natural: a glass disc that stretches into a rounded arrow as the Pencil leans, like iPadOS. Rich: glow, tilt beam and arrows. Classic: a plain ring.",
                Segmented(new[] { "Natural", "Rich", "Classic" }, () => S.Int("ghostStyle", 2) switch { 2 => 0, 1 => 1, _ => 2 },
                          i => { S.SetInt("ghostStyle", i switch { 0 => 2, 1 => 1, _ => 0 }); SyncPreview(); })));
            rows.Children.Add(Row("Show tilt", "The ghost stretches towards where the Pencil leans — the longer, the flatter you hold it.",
                Toggle(() => S.Bool("ghostTilt", true), b => { S.SetBool("ghostTilt", b); SyncPreview(); })));
            rows.Children.Add(Row("Animate", "Rich style only: arrows flow towards the tip and the colours slowly turn.",
                Toggle(() => S.Bool("ghostAnim", true), b => { S.SetBool("ghostAnim", b); SyncPreview(); })));
            rows.Children.Add(Row("Smoothing", "Steadies the hovering ghost. It adapts: firm while the Pencil is still, almost no lag when it moves. Strokes are never smoothed by this.",
                Slider(0, 1, () => S.Num("hoverSmoothing", 0.5), v => S.SetNum("hoverSmoothing", v))));
            rows.Children.Add(Row("Keep visible while drawing", "The ghost normally hides when the Pencil touches, because the app shows its own brush.",
                Toggle(() => S.Bool("ghostContact", false), b => S.SetBool("ghostContact", b))));
            rows.Children.Add(Row("Size", null, Slider(0.4, 3, () => S.Num("ghostSize", 1), v => { S.SetNum("ghostSize", v); SyncPreview(); })));
            rows.Children.Add(Row("Opacity", null, Slider(0.15, 1, () => S.Num("ghostOpacity", 1), v => { S.SetNum("ghostOpacity", v); SyncPreview(); })));
            rows.Children.Add(Row("Color", "Natural tints the disc lightly with it.", Swatches("ghostColor", "FFFFFF", _ => SyncPreview())));
            rows.Children.Add(Row("Second color", "Rich style: the gradient runs from the first colour to this one.", Swatches("ghostColor2", "A07BFF", _ => SyncPreview())));
            rows.Children.Add(Row("Eraser color", null, Swatches("eraserColor", "FF7366", _ => SyncPreview())));
            look.Children.Add(rows);
            preview.Margin = new Thickness(24, 8, 0, 0); preview.VerticalAlignment = VerticalAlignment.Top;
            Grid.SetColumn(preview, 1); look.Children.Add(preview);

            View = Page("Hover & ghost", "Apple Pencil is detected a centimetre above the glass (iPad Pro M2 and newer). Choose what that does on Windows.",
                Card("Hover mode", modes),
                Card("Ghost look", look),
                Card("Cursor",
                    Row("Return the mouse cursor after a stroke", "The cursor jumps back to where it was before you drew.", Toggle(() => S.Bool("restoreCursor", false), b => S.SetBool("restoreCursor", b)))),
                Card("On the iPad",
                    Row("Ghost ring on the iPad", null, Toggle(() => S.Bool("ipadGhost", true), b => S.SetBool("ipadGhost", b))),
                    Row("Stroke trail on the iPad", "A short fading line — instant feedback while the PC renders.", Toggle(() => S.Bool("ipadTrail", true), b => S.SetBool("ipadTrail", b)))));
        }

        void SyncPreview()
        {
            var L = preview.Look;
            L.Style = S.Int("ghostStyle", 2); L.ShowTilt = S.Bool("ghostTilt", true); L.Anim = S.Bool("ghostAnim", true);
            L.ColA = Hex(S.Str("ghostColor", "FFFFFF"), 0xFFFFFF); L.ColB = Hex(S.Str("ghostColor2", "A07BFF"), 0xA07BFF);
            L.EraserCol = Hex(S.Str("eraserColor", "FF7366"), 0xFF7366); L.Opacity = S.Num("ghostOpacity", 1);
            preview.SizeSetting = S.Num("ghostSize", 1);
        }

        int frame;
        public override void Tick() { if ((frame++ & 1) == 0) preview.Tick(E.Pen); } // ~30 fps is plenty for a preview

        static uint Hex(string h, uint def) { try { return Convert.ToUInt32(h.TrimStart('#'), 16); } catch { return def; } }

        static Color C(string hex) { try { uint v = Convert.ToUInt32(hex.TrimStart('#'), 16); return Color.FromRgb((byte)(v >> 16), (byte)(v >> 8), (byte)v); } catch { return System.Windows.Media.Colors.White; } }

        UIElement Swatches(string key, string def, Action<Color>? onPick)
        {
            var sp = new StackPanel { Orientation = Orientation.Horizontal };
            void Paint()
            {
                foreach (Border b in sp.Children) b.BorderBrush = ((string)b.Tag).Equals(S.Str(key, def), StringComparison.OrdinalIgnoreCase) ? Brushes.White : Brushes.Transparent;
            }
            foreach (var (name, rgb) in Colors)
            {
                var hex = rgb.ToString("X6");
                var b = new Border { Width = 26, Height = 26, CornerRadius = new CornerRadius(13), Margin = new Thickness(4, 0, 0, 0), BorderThickness = new Thickness(2), Tag = hex, ToolTip = name, Cursor = System.Windows.Input.Cursors.Hand,
                                     Child = new Border { CornerRadius = new CornerRadius(10), Margin = new Thickness(2), Background = new SolidColorBrush(C(hex)) } };
                b.MouseLeftButtonUp += (_, _) => { S.SetStr(key, hex); onPick?.Invoke(C(hex)); Paint(); };
                sp.Children.Add(b);
            }
            Paint();
            return sp;
        }
    }

    // ------------------------------------------------------------------ Mapping
    sealed class MappingPage : PageBase
    {
        readonly MonitorMap map = new();
        readonly TextBlock info = Text("", 12.5, "TextDim");
        readonly TextBlock streamState = Text("", 12.5, "TextDim");

        public MappingPage()
        {
            map.Selected = S.Int("monitor", 0);
            map.Region = new Rect(S.Int("regionX", 0), S.Int("regionY", 0), S.Int("regionW", 1920), S.Int("regionH", 1080));
            map.RegionMode = map.Selected == -2;
            map.Changed += () =>
            {
                if (map.Selected == -2) { S.SetInt("regionX", (int)map.Region.X); S.SetInt("regionY", (int)map.Region.Y); S.SetInt("regionW", (int)map.Region.Width); S.SetInt("regionH", (int)map.Region.Height); }
                S.SetInt("monitor", map.Selected); Info();
            };
            int Mode() => map.Selected == -1 ? 1 : map.Selected == -2 ? 2 : 0;
            var mode = Segmented(new[] { "One monitor", "All monitors", "Custom region" }, Mode, i =>
            {
                map.RegionMode = i == 2;
                if (i == 0) map.Selected = Math.Max(0, S.Int("monitor", 0));
                else if (i == 1) map.Selected = -1;
                else map.Selected = -2;
                map.InvalidateVisual(); map.Commit();
            });
            Info();
            View = Page("Screen mapping", "Which part of your desktop the iPad surface covers. The iPad shows a frame with the same proportions, so circles stay round.",
                Card("Area", mode, new Border { Height = 12 }, map, info),
                Card("iPad surface",
                    Row("Keep proportions", "Letterbox the iPad surface to the PC area's aspect ratio (recommended).", Toggle(() => S.Bool("ipadAspect", true), b => S.SetBool("ipadAspect", b)))),
                Card("Screen on the iPad", "Shows the mapped area live on the iPad, so you draw where you look. Hardware H.264 (NVIDIA, AMD or Intel graphics); frames are only sent when the screen changes.",
                    Row("Show the PC screen on the iPad", null, Toggle(() => S.Bool("stream", false), b => S.SetBool("stream", b))),
                    Row("Frame rate", "120 needs an iPad with ProMotion and a strong link.",
                        Segmented(new[] { "30", "60", "120" }, () => S.Int("streamFps", 60) switch { <= 30 => 0, <= 60 => 1, _ => 2 },
                                  i => S.SetInt("streamFps", i switch { 0 => 30, 1 => 60, _ => 120 }))),
                    Row("Quality", "Higher looks sharper but needs more bandwidth. Wi‑Fi: Balanced. USB: High or Max.",
                        Segmented(new[] { "Light", "Balanced", "High", "Max" }, () => S.Int("streamKbps", 30000) switch { <= 10000 => 0, <= 30000 => 1, <= 60000 => 2, _ => 3 },
                                  i => S.SetInt("streamKbps", i switch { 0 => 10000, 1 => 30000, 2 => 60000, _ => 100000 }))),
                    Row("Only over USB", "Keep Wi‑Fi for the pen alone.", Toggle(() => S.Bool("streamUsbOnly", false), b => S.SetBool("streamUsbOnly", b))),
                    streamState));
            OnStatus(StreamState);
        }

        void StreamState()
        {
            var s = E.Status;
            streamState.Margin = new Thickness(0, 8, 0, 0);
            streamState.Text = !S.Bool("stream", false) ? "Off."
                : s.Video.Length > 0 ? $"Streaming {s.Video} · {s.VideoFps:0} fps · {s.VideoMbps:0.0} Mbit/s"
                : !s.Connected ? "Starts when the iPad connects."
                : S.Bool("streamUsbOnly", false) && s.Path != 1 ? "Waiting for USB."
                : "Starting… (update the iPad app if this stays)";
        }

        void Info()
        {
            info.Margin = new Thickness(0, 10, 0, 0);
            info.Text = map.Selected switch
            {
                -1 => "The whole virtual desktop (all monitors).",
                -2 => $"Custom region {map.Region.Width:0}×{map.Region.Height:0} at {map.Region.X:0}, {map.Region.Y:0} — drag on the layout to redraw it.",
                _ => $"Monitor {map.Selected + 1} — click another monitor to switch.",
            };
        }
    }

    // ------------------------------------------------------------------ Touch
    sealed class TouchPage : PageBase
    {
        readonly TextBlock modeHelp = Text("", 12.5, "TextDim");
        readonly StackPanel gestures = new(), trackpad = new();

        public TouchPage()
        {
            var mode = Segmented(new[] { "Off", "Gestures", "Touchscreen", "Trackpad" }, () => S.Int("fingerMode", 1), i => { S.SetInt("fingerMode", i); Sync(); });
            gestures.Children.Add(Card("Gestures", "Finger gestures on the iPad, mapped to actions on the PC. The Pencil never triggers them, so palms are safe.",
                Settings.Triggers.Where(t => t.Key.StartsWith("gesture.")).Select(t => (UIElement)Row(t.Label, null, new ActionEditor(() => S.TriggerAction(t.Key), a => S.SetTriggerAction(t.Key, a)))).Concat(new UIElement[] {
                    Row("Pinch", "Zoom in your app.", Combo(new[] { "Off", "Ctrl + mouse wheel (most apps)", "Mouse wheel (Blender)", "Ctrl + / Ctrl −" }, () => S.Int("pinchMode", 1), i => S.SetInt("pinchMode", i), 260)),
                    Row("Two-finger drag", "Move around the canvas.", Combo(new[] { "Off", "Scroll", "Middle-drag (Blender orbit)", "Shift + middle-drag (Blender pan)", "Space + drag (Photoshop, Krita, CSP)" }, () => S.Int("panMode", 1), i => S.SetInt("panMode", i), 260)),
                }).ToArray()));
            trackpad.Children.Add(Card("Trackpad",
                Row("Speed", "One finger moves the cursor, tap = click, two-finger tap = right click, two fingers scroll.", Slider(0.3, 5, () => S.Num("trackpadSpeed", 1.6), v => S.SetNum("trackpadSpeed", v)))));
            View = Page("Touch & gestures", "What your fingers do on the iPad. The Pencil always draws; fingers never do.",
                Card("Finger mode", mode, modeHelp), gestures, trackpad);
            Sync();
        }

        void Sync()
        {
            int m = S.Int("fingerMode", 1);
            modeHelp.Margin = new Thickness(0, 12, 0, 0);
            modeHelp.Text = m switch
            {
                0 => "Fingers are ignored completely (pure palm rejection).",
                1 => "Taps, long press, pinch and two-finger drag run the actions below.",
                2 => "Fingers become a real Windows multi-touch screen inside the mapped area — apps get native touch (pinch-zoom, rotate, panning).",
                _ => "The iPad works like a laptop trackpad for the mouse cursor.",
            };
            gestures.Visibility = m == 1 ? Visibility.Visible : Visibility.Collapsed;
            trackpad.Visibility = m == 3 ? Visibility.Visible : Visibility.Collapsed;
        }
    }

    // ------------------------------------------------------------------ Buttons & express keys
    sealed class ButtonsPage : PageBase
    {
        readonly StackPanel list = new();
        List<ExpressKey> keys;

        static readonly (string Name, ExpressKey[] Keys)[] Presets =
        {
            ("Default", Settings.DefaultExpress),
            ("Photoshop", K(("Undo", "keys:ctrl+z"), ("Redo", "keys:ctrl+shift+z"), ("Brush", "keys:b"), ("Eraser", "keys:e"), ("Hand", "keys:space"), ("Eyedrop", "keys:alt"), ("Size -", "keys:["), ("Size +", "keys:]"), ("Zoom in", "keys:ctrl+="), ("Zoom out", "keys:ctrl+-"))),
            ("Krita", K(("Undo", "keys:ctrl+z"), ("Redo", "keys:ctrl+shift+z"), ("Brush", "keys:b"), ("Eraser", "keys:e"), ("Pan", "keys:space"), ("Pick", "keys:ctrl"), ("Size -", "keys:["), ("Size +", "keys:]"), ("Rotate", "keys:shift+space"), ("Reset", "keys:5"))),
            ("Clip Studio", K(("Undo", "keys:ctrl+z"), ("Redo", "keys:ctrl+y"), ("Pen", "keys:p"), ("Eraser", "keys:e"), ("Hand", "keys:space"), ("Eyedrop", "keys:alt"), ("Size -", "keys:["), ("Size +", "keys:]"), ("Rotate", "keys:r"), ("Fit", "keys:ctrl+0"))),
            ("Blender sculpt", K(("Undo", "keys:ctrl+z"), ("Redo", "keys:ctrl+shift+z"), ("Orbit", "keys:alt"), ("Pan", "keys:shift"), ("Invert", "keys:ctrl"), ("Smooth", "keys:shift"), ("Radius", "keys:f"), ("Strength", "keys:shift+f"), ("Frame", "keys:num."), ("Mask", "keys:m"))),
        };
        static ExpressKey[] K(params (string L, string A)[] k) => k.Select(x => new ExpressKey { Label = x.L, Action = x.A }).ToArray();

        public ButtonsPage()
        {
            keys = S.Express;
            var presetCombo = Combo(Presets.Select(p => p.Name).Prepend("Load a preset…").ToArray(), () => 0, i =>
            {
                if (i <= 0) return;
                keys = Presets[i - 1].Keys.Select(k => new ExpressKey { Label = k.Label, Action = k.Action }).ToList(); Commit(); Build();
            }, 200);
            View = Page("Buttons & keys", "Apple Pencil gestures and the on-screen express keys on the iPad.",
                Card("Apple Pencil",
                    Row("Double-tap", "Apple Pencil 2 and Pro.", new ActionEditor(() => S.TriggerAction("pencil.doubleTap"), a => S.SetTriggerAction("pencil.doubleTap", a))),
                    Row("Squeeze", "Apple Pencil Pro. Held while squeezing.", new ActionEditor(() => S.TriggerAction("pencil.squeeze"), a => S.SetTriggerAction("pencil.squeeze", a)))),
                Card("Express keys", "Buttons along the edge of the iPad. Held keys stay down while your finger is on the button — great for Space (pan), Ctrl, Alt.",
                    Row("Show express keys", null, Toggle(() => S.Bool("expressKeys", true), b => S.SetBool("expressKeys", b))),
                    Row("Side", null, Segmented(new[] { "Left", "Right" }, () => S.Int("expressSide", 0), i => S.SetInt("expressSide", i))),
                    new Border { Height = 8 },
                    list,
                    HStack(8, Button("Add key", () => { keys.Add(new ExpressKey { Label = "Key", Action = "keys:ctrl+s" }); Commit(); Build(); }, icon: ""), presetCombo)));
            Build();
        }

        void Commit() => S.Express = keys;

        void Build()
        {
            list.Children.Clear();
            for (int i = 0; i < keys.Count; i++)
            {
                int idx = i; var k = keys[i];
                var g = new Grid { Margin = new Thickness(0, 0, 0, 8) };
                g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(28) });
                g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(150) });
                g.ColumnDefinitions.Add(new ColumnDefinition());
                g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                var n = Text($"{i + 1}", 12, "TextFaint"); n.VerticalAlignment = VerticalAlignment.Center; g.Children.Add(n);
                var label = Input(() => k.Label, v => { k.Label = v; Commit(); }, 140); Grid.SetColumn(label, 1); g.Children.Add(label);
                var ed = new ActionEditor(() => k.Action, a => { k.Action = a; Commit(); }, 180); Grid.SetColumn(ed, 2); g.Children.Add(ed);
                var btns = HStack(4,
                    Btn("", () => { if (idx > 0) { (keys[idx - 1], keys[idx]) = (keys[idx], keys[idx - 1]); Commit(); Build(); } }),
                    Btn("", () => { if (idx < keys.Count - 1) { (keys[idx + 1], keys[idx]) = (keys[idx], keys[idx + 1]); Commit(); Build(); } }),
                    Btn("", () => { keys.RemoveAt(idx); Commit(); Build(); }));
                Grid.SetColumn(btns, 3); g.Children.Add(btns);
                list.Children.Add(g);
            }
        }

        static Button Btn(string glyph, Action a)
        {
            var b = Button("", a);
            b.Content = Icon(glyph, 12, "TextDim"); b.Padding = new Thickness(9, 7, 9, 7);
            return b;
        }
    }

    // ------------------------------------------------------------------ Blender
    sealed class BlenderPage : PageBase
    {
        readonly StackPanel installs = new();
        readonly Border state = new();

        public BlenderPage()
        {
            View = Page("Blender Link", "A Blender add-on that talks to Pero directly.",
                Card(null, HStack(12, Text("Status", 14, weight: FontWeights.SemiBold), state)),
                Card("What it does",
                    Text("• Blender's own brush cursor follows the Pencil while it hovers over Blender — even in Ghost mode. One circle, and it lies on the surface.\n" +
                         "• F / Shift+F: press the key, touch the tablet and drag to resize the brush or change its strength; lift to confirm, Esc cancels.\n" +
                         "• A Pero panel in the 3D view sidebar (N) shows live pressure, tilt and hover.\n" +
                         "• Express keys and gestures can run any Blender operator (action “Blender operator”, e.g. ed.undo, view3d.view_selected, sculpt.symmetrize).\n" +
                         "• Pressure itself comes through Windows Ink as usual: Blender › Preferences › Input › Tablet API = Windows Ink (or Automatic).", 13, "TextDim")),
                Card("Install", "Copies the add-on into Blender's user scripts and enables it.", installs),
                Card("Tips",
                    Text("For sculpting, try Touch › Two-finger drag = Middle-drag (orbit) and Pinch = Mouse wheel. Set a few express keys to Ctrl (invert), Shift (smooth) and F (radius).", 13, "TextDim")));
            OnStatus(Status);
            Refresh();
        }

        void Status()
        {
            if (E.Status.BlenderClients > 0) SetPill(state, $"Blender connected ({E.Status.BlenderClients})", "Good");
            else SetPill(state, "Blender not connected", "TextDim");
        }

        void Refresh()
        {
            installs.Children.Clear();
            var list = BlenderLink.Find();
            if (list.Count == 0) { installs.Children.Add(Text("No Blender found. Install Blender from blender.org or Steam, start it once, then come back.", 13, "TextDim")); return; }
            foreach (var i in list)
            {
                var st = i.AddonUpToDate ? Pill("Installed", "Good") : i.AddonInstalled ? Pill("Update available", "Warn") : Pill("Not installed", "TextDim");
                var msg = Text("", 12, "TextDim");
                Button? btn = null;
                btn = Button(i.AddonUpToDate ? "Reinstall" : i.AddonInstalled ? "Update" : "Install & enable", async () =>
                {
                    btn!.IsEnabled = false; msg.Text = "Working… (runs Blender in the background)";
                    var r = await Task.Run(() => { try { return BlenderLink.InstallAddon(i); } catch (Exception e) { return "Failed: " + e.Message; } });
                    msg.Text = r; btn.IsEnabled = true;
                }, accent: !i.AddonUpToDate);
                var left = new StackPanel();
                left.Children.Add(HStack(10, Text($"Blender {i.Version}", 14, weight: FontWeights.SemiBold), st));
                left.Children.Add(Text(i.Exe ?? "blender.exe not found (enable the add-on manually after copying)", 11.5, "TextFaint"));
                left.Children.Add(msg);
                var g = new Grid { Margin = new Thickness(0, 6, 0, 6) };
                g.ColumnDefinitions.Add(new ColumnDefinition()); g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                g.Children.Add(left); Grid.SetColumn(btn, 1); btn.VerticalAlignment = VerticalAlignment.Center; g.Children.Add(btn);
                installs.Children.Add(g);
            }
        }
    }

    // ------------------------------------------------------------------ Connection
    sealed class ConnectionPage : PageBase
    {
        readonly StackPanel devices = new();
        readonly TextBlock usbState = Text("", 13, "TextDim");
        string manual = "";
        long lastDev;

        public ConnectionPage()
        {
            manual = S.Str("host", "");
            View = Page("Connection", "Pero finds the iPad over USB and Wi-Fi by itself and always prefers USB.",
                Card("Methods",
                    Row("USB", "Lowest, steadiest latency. Needs Apple's driver service.", Toggle(() => S.Bool("useUsb", true), b => S.SetBool("useUsb", b))),
                    Row("Wi-Fi", "Same network. Pen data goes over UDP with redundancy, so a lost packet never sticks the pen.", Toggle(() => S.Bool("useWifi", true), b => S.SetBool("useWifi", b)))),
                Card("USB driver", usbState, new Border { Height = 8 },
                    HStack(8, Button("Get Apple Devices (Microsoft Store)", () => Open("ms-windows-store://pdp/?productid=9NP83LWLPZ9K"), accent: true, icon: ""))),
                Card("iPads on this network", devices),
                Card("Manual address", "If Bonjour is blocked on your network, type the IP shown on the iPad.",
                    Row("iPad IP", null, HStack(8, Input(() => manual, v => manual = v.Trim(), 170, "e.g. 192.168.1.23"),
                        Button("Connect", () => { S.SetStr("host", manual); E.Send("connect " + manual); }, accent: true)))),
                Card("The iPad app",
                    Text("Pero for iPad is built from source with Xcode (free Apple ID is enough). See the README on GitHub — Claude Code can build and install it for you on a Mac.", 13, "TextDim"),
                    new Border { Height = 8 },
                    Button("Open GitHub", () => Open("https://github.com/whostea/pero"), icon: "")));
            OnStatus(Usb);
            Devices();
        }

        void Usb()
        {
            var s = E.Status;
            usbState.Text = !s.UsbService && s.UsbCable > 0 && AppleUsb.Installed ? "Starting Apple's USB service… (if this stays, open the Apple Devices app once)"
                : !s.UsbService && s.UsbCable > 0 ? "Your iPad is plugged in, but Windows can't talk to it yet: install the free “Apple Devices” app, then unplug and replug the iPad. Until then Pero uses Wi‑Fi."
                : !s.UsbService ? "Apple Mobile Device Service is not running. Install the free “Apple Devices” app (or iTunes) to use USB."
                : s.UsbDevices > 0 ? $"Ready · {s.UsbDevices} Apple device(s) on USB" + (s.Path == 1 ? " · in use" : " · open Pero on the iPad")
                : "Ready · plug the iPad in with a cable and tap Trust.";
        }

        void Devices()
        {
            devices.Children.Clear();
            if (E.Devices.Count == 0) { devices.Children.Add(Text("Searching… (Bonjour)", 13, "TextDim")); return; }
            foreach (var (ip, name) in E.Devices)
            {
                bool active = E.Status.Connected && E.Status.Ip == ip;
                var g = new Grid { Margin = new Thickness(0, 4, 0, 4) };
                g.ColumnDefinitions.Add(new ColumnDefinition()); g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                var l = new StackPanel(); l.Children.Add(Text(name, 13.5, weight: FontWeights.SemiBold)); l.Children.Add(Text(ip, 12, "TextDim"));
                g.Children.Add(l);
                UIElement right = active ? Pill("Connected", "Good") : Button("Connect", () => E.Send("connect " + ip));
                Grid.SetColumn(right, 1); ((FrameworkElement)right).VerticalAlignment = VerticalAlignment.Center; g.Children.Add(right);
                devices.Children.Add(g);
            }
        }

        public override void Tick()
        {
            if (Environment.TickCount64 - lastDev > 1500) { lastDev = Environment.TickCount64; Devices(); }
        }
    }

    // ------------------------------------------------------------------ About
    sealed class AboutPage : PageBase
    {
        readonly TextBox log = new() { IsReadOnly = true, Height = 260, FontFamily = new FontFamily("Cascadia Mono, Consolas"), FontSize = 11.5, VerticalScrollBarVisibility = ScrollBarVisibility.Auto, TextWrapping = TextWrapping.NoWrap, HorizontalScrollBarVisibility = ScrollBarVisibility.Auto };

        public AboutPage()
        {
            log.Text = string.Join("\n", App.LogLines);
            OnLog(Append);
            View = Page("About", $"Pero {typeof(App).Assembly.GetName().Version?.ToString(3)} · open source (MIT) · iPad + Apple Pencil as a Windows pen tablet.",
                Card("General",
                    Row("Start with Windows", "Starts quietly in the tray.", Toggle(() => Autostart.Enabled, b => Autostart.Set(b))),
                    Row("Settings file", Settings.FilePath, Button("Open folder", () => Open(Settings.Dir), icon: "")),
                    Row("Reset everything", "Back to defaults (keeps nothing).", Button("Reset", () => { if (MessageBox.Show("Reset all Pero settings?", "Pero", MessageBoxButton.YesNo) == MessageBoxResult.Yes) S.ResetAll(); }))),
                Card("Engine log", log),
                Card(null, HStack(8, Button("GitHub", () => Open("https://github.com/whostea/pero"), icon: ""), Button("Report a problem", () => Open("https://github.com/whostea/pero/issues"), icon: ""))));
            log.Loaded += (_, _) => log.ScrollToEnd();
        }

        void Append(string s) { log.AppendText("\n" + s); if (log.LineCount > 600) log.Text = string.Join("\n", App.LogLines); log.ScrollToEnd(); }
    }
}
