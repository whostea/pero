using System;
using System.Collections.Generic;
using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Pero.Controls;
using Pero.Pages;

namespace Pero
{
    public partial class MainWindow : Window
    {
        readonly List<(string Icon, string Name, Func<IPage> Make)> pages = new()
        {
            ("", "Overview", () => new OverviewPage()),
            ("", "Pen & pressure", () => new PenPage()),
            ("", "Hover & ghost", () => new HoverPage()),
            ("", "Screen mapping", () => new MappingPage()),
            ("", "Touch & gestures", () => new TouchPage()),
            ("", "Buttons & keys", () => new ButtonsPage()),
            ("", "Blender Link", () => new BlenderPage()),
            ("", "Connection", () => new ConnectionPage()),
            ("", "About", () => new AboutPage()),
        };
        IPage? current;
        readonly DispatcherTimer tick = new() { Interval = TimeSpan.FromMilliseconds(16) };

        public MainWindow()
        {
            InitializeComponent();
            for (int i = 0; i < pages.Count; i++)
            {
                int idx = i;
                var sp = new StackPanel { Orientation = Orientation.Horizontal };
                sp.Children.Add(new TextBlock { Text = pages[i].Icon, FontFamily = new FontFamily("Segoe Fluent Icons, Segoe MDL2 Assets"), FontSize = 15, Width = 26, VerticalAlignment = VerticalAlignment.Center, Foreground = null });
                sp.Children.Add(new TextBlock { Text = pages[i].Name, VerticalAlignment = VerticalAlignment.Center, Foreground = null });
                // icons/labels inherit the nav item's foreground (dim when not selected)
                foreach (TextBlock t in sp.Children) t.SetBinding(TextBlock.ForegroundProperty, new System.Windows.Data.Binding("Foreground") { RelativeSource = new System.Windows.Data.RelativeSource(System.Windows.Data.RelativeSourceMode.FindAncestor, typeof(RadioButton), 1) });
                var rb = new RadioButton { Content = sp, Style = (Style)FindResource("NavItem"), GroupName = "nav" };
                rb.Checked += (_, _) => Show(idx);
                Nav.Children.Add(rb);
            }
            ((RadioButton)Nav.Children[0]).IsChecked = true;
            tick.Tick += (_, _) => current?.Tick();
            App.Engine.StatusChanged += UpdateStatus;
            UpdateStatus();
            SourceInitialized += (_, _) => { if (Core.Native.ApplyBackdrop(this)) Background = Brushes.Transparent; };
            IsVisibleChanged += (_, _) => { if (IsVisible) tick.Start(); else tick.Stop(); };
        }

        public void Show(int idx)
        {
            current?.Dispose();
            current = pages[idx].Make();
            PageHost.Content = current.View;
            Scroller.ScrollToTop();
            if (Nav.Children[idx] is RadioButton rb && rb.IsChecked != true) rb.IsChecked = true;
        }

        void UpdateStatus()
        {
            var s = App.Engine.Status;
            if (!s.EngineUp) { StatusDot.Fill = UI.Res("Bad"); StatusText.Text = "Engine not running"; StatusSub.Text = "restarting…"; }
            else if (!s.Connected) { StatusDot.Fill = UI.Res("Warn"); StatusText.Text = "Waiting for iPad"; StatusSub.Text = "open Pero on the iPad"; }
            else { StatusDot.Fill = UI.Res("Good"); StatusText.Text = s.Peer; StatusSub.Text = $"{s.PathName} · {s.Rtt:0.0} ms"; }
        }

        void Min_Click(object s, RoutedEventArgs e) => WindowState = WindowState.Minimized;
        void Max_Click(object s, RoutedEventArgs e) => WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;
        void Close_Click(object s, RoutedEventArgs e) => Hide(); // keeps running in the tray

        protected override void OnStateChanged(EventArgs e)
        {
            base.OnStateChanged(e);
            Root.Margin = WindowState == WindowState.Maximized ? new Thickness(7) : new Thickness(0); // keep content inside the screen when maximized
        }

        /// Headless screenshots of every page for docs/tests: Pero.exe --shot DIR (no window is shown).
        public void RenderPages(string dir)
        {
            Directory.CreateDirectory(dir);
            Background = UI.Res("WindowBg");
            for (int i = 0; i < pages.Count; i++)
            {
                Show(i);
                for (int k = 0; k < 30; k++) current!.Tick();
                Root.Measure(new Size(Width, Height)); Root.Arrange(new Rect(0, 0, Width, Height)); Root.UpdateLayout();
                var bg = new System.Windows.Shapes.Rectangle { Fill = UI.Res("WindowBg") };
                var rtb = new RenderTargetBitmap((int)Width, (int)Height, 96, 96, PixelFormats.Pbgra32);
                bg.Measure(new Size(Width, Height)); bg.Arrange(new Rect(0, 0, Width, Height)); rtb.Render(bg);
                rtb.Render(Root);
                var enc = new PngBitmapEncoder(); enc.Frames.Add(BitmapFrame.Create(rtb));
                using var f = File.Create(Path.Combine(dir, $"{i:00}-{pages[i].Name.Split(' ')[0].ToLowerInvariant()}.png")); enc.Save(f);
            }
        }
    }
}
