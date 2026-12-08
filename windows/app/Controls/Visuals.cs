using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media;
using Pero.Core;

namespace Pero.Controls
{
    static class Pal
    {
        public static readonly Color Accent = Color.FromRgb(0x5A, 0xA0, 0xFF), Accent2 = Color.FromRgb(0xA0, 0x7B, 0xFF);
        public static Brush B(Color c, byte a = 255) { var b = new SolidColorBrush(Color.FromArgb(a, c.R, c.G, c.B)); b.Freeze(); return b; }
        public static Pen P(Color c, double w, byte a = 255) { var p = new Pen(B(c, a), w) { StartLineCap = PenLineCap.Round, EndLineCap = PenLineCap.Round, LineJoin = PenLineJoin.Round }; p.Freeze(); return p; }
        public static readonly Brush Grid = B(Colors.White, 0x10), Text = B(Color.FromRgb(0x8D, 0x95, 0xA8));
        public static FormattedText T(string s, double size, Brush b, double dpi) =>
            new(s, CultureInfo.InvariantCulture, FlowDirection.LeftToRight, new Typeface("Segoe UI"), size, b, dpi);
    }

    /// <summary>
    /// Pressure curve editor: cubic bezier (0,0)-(c1)-(c2)-(1,1), plus threshold (dead zone) and output min/max.
    /// Drag the two handles. A live dot shows the current pencil pressure going through the curve.
    /// </summary>
    public sealed class CurveEditor : FrameworkElement
    {
        public Point C1 = new(0.25, 0.25), C2 = new(0.75, 0.75);
        public double Min, Max = 1, Threshold;
        public double? LiveRaw, LiveOut;
        public event Action? Changed;
        int drag = 0;
        const double Pad = 28;

        public CurveEditor() { Height = 300; Cursor = Cursors.Cross; }

        Rect Area => new(Pad, 10, Math.Max(10, ActualWidth - Pad - 10), Math.Max(10, ActualHeight - 10 - Pad));
        Point ToScreen(double x, double y) { var a = Area; return new(a.X + x * a.Width, a.Bottom - y * a.Height); }
        Point FromScreen(Point p) { var a = Area; return new(Math.Clamp((p.X - a.X) / a.Width, 0, 1), Math.Clamp((a.Bottom - p.Y) / a.Height, 0, 1)); }
        // handle positions are drawn in the transformed space (threshold / min / max applied)
        Point Eff(Point c) => new(Threshold + c.X * (1 - Threshold), Min + (Max - Min) * c.Y);
        Point Uneff(Point e) => new(Math.Clamp((e.X - Threshold) / Math.Max(0.01, 1 - Threshold), 0, 1), Math.Clamp((e.Y - Min) / Math.Max(0.01, Max - Min), 0, 1));

        static Point Bez(Point c1, Point c2, double t)
        {
            double u = 1 - t;
            return new(3 * u * u * t * c1.X + 3 * u * t * t * c2.X + t * t * t, 3 * u * u * t * c1.Y + 3 * u * t * t * c2.Y + t * t * t);
        }

        protected override void OnRender(DrawingContext dc)
        {
            double dpi = VisualTreeHelper.GetDpi(this).PixelsPerDip;
            var a = Area;
            dc.DrawRoundedRectangle(Pal.B(Colors.Black, 0x30), null, new Rect(a.X - 1, a.Y - 1, a.Width + 2, a.Height + 2), 8, 8);
            for (int i = 1; i < 4; i++)
            {
                var gp = new Pen(Pal.Grid, 1);
                dc.DrawLine(gp, ToScreen(i / 4.0, 0), ToScreen(i / 4.0, 1));
                dc.DrawLine(gp, ToScreen(0, i / 4.0), ToScreen(1, i / 4.0));
            }
            dc.DrawLine(Pal.P(Colors.White, 1, 0x22), ToScreen(0, 0), ToScreen(1, 1)); // linear reference
            if (Threshold > 0) dc.DrawRectangle(Pal.B(Colors.Black, 0x40), null, new Rect(ToScreen(0, 1), ToScreen(Threshold, 0)));
            dc.DrawText(Pal.T("pencil pressure →", 11, Pal.Text, dpi), new Point(a.X, a.Bottom + 8));
            var ty = Pal.T("output →", 11, Pal.Text, dpi);
            dc.PushTransform(new RotateTransform(-90, 8, a.Bottom)); dc.DrawText(ty, new Point(8, a.Bottom - 6)); dc.Pop();

            // curve
            var geo = new StreamGeometry();
            using (var g = geo.Open())
            {
                g.BeginFigure(ToScreen(0, Min), false, false);
                if (Threshold > 0) g.LineTo(ToScreen(Threshold, Min), true, true);
                for (int i = 0; i <= 96; i++) { var p = Eff(Bez(C1, C2, i / 96.0)); g.LineTo(ToScreen(p.X, p.Y), true, true); }
            }
            geo.Freeze();
            var grad = new LinearGradientBrush(Pal.Accent, Pal.Accent2, 0); grad.Freeze();
            dc.DrawGeometry(null, new Pen(Pal.B(Pal.Accent, 0x40), 9) { LineJoin = PenLineJoin.Round }, geo);
            dc.DrawGeometry(null, new Pen(grad, 3) { LineJoin = PenLineJoin.Round, StartLineCap = PenLineCap.Round, EndLineCap = PenLineCap.Round }, geo);

            // handles
            var e1 = ToScreen(Eff(C1).X, Eff(C1).Y); var e2 = ToScreen(Eff(C2).X, Eff(C2).Y);
            dc.DrawLine(Pal.P(Colors.White, 1, 0x55), ToScreen(Threshold, Min), e1);
            dc.DrawLine(Pal.P(Colors.White, 1, 0x55), ToScreen(1, Max), e2);
            foreach (var (pt, i) in new[] { (e1, 1), (e2, 2) })
            {
                dc.DrawEllipse(Pal.B(Colors.Black, 0x60), null, pt, 11, 11);
                dc.DrawEllipse(Brushes.White, null, pt, drag == i ? 9 : 7.5, drag == i ? 9 : 7.5);
                dc.DrawEllipse(Pal.B(i == 1 ? Pal.Accent : Pal.Accent2), null, pt, 4, 4);
            }

            // live pressure
            if (LiveRaw is double r && LiveOut is double o)
            {
                var lp = ToScreen(r, o);
                dc.DrawLine(Pal.P(Colors.White, 1, 0x40), ToScreen(r, 0), lp);
                dc.DrawEllipse(Pal.B(Colors.White, 0x30), null, lp, 14, 14);
                dc.DrawEllipse(Brushes.White, null, lp, 5, 5);
                dc.DrawText(Pal.T($"{r:0.00} → {o:0.00}", 11.5, Brushes.White, dpi), new Point(Math.Min(lp.X + 12, a.Right - 70), Math.Max(a.Y, lp.Y - 22)));
            }
        }

        protected override void OnMouseDown(MouseButtonEventArgs e)
        {
            var p = e.GetPosition(this);
            var e1 = ToScreen(Eff(C1).X, Eff(C1).Y); var e2 = ToScreen(Eff(C2).X, Eff(C2).Y);
            double d1 = (p - e1).Length, d2 = (p - e2).Length;
            drag = Math.Min(d1, d2) < 24 ? (d1 < d2 ? 1 : 2) : (d1 < d2 ? 1 : 2); // clicking anywhere grabs the nearest handle
            CaptureMouse(); Move(p);
        }
        protected override void OnMouseMove(MouseEventArgs e) { if (drag != 0) Move(e.GetPosition(this)); }
        protected override void OnMouseUp(MouseButtonEventArgs e) { drag = 0; ReleaseMouseCapture(); InvalidateVisual(); }
        void Move(Point p)
        {
            var c = Uneff(FromScreen(p));
            if (drag == 1) C1 = c; else C2 = c;
            InvalidateVisual(); Changed?.Invoke();
        }
    }

    /// <summary>Live view of the pen: mapped screen area, position, hover ring, recent strokes, pressure and tilt.</summary>
    public sealed class PenView : FrameworkElement
    {
        public double Aspect = 16.0 / 9;
        readonly List<(Point P, double W, long T)> trail = new();
        PenState pen; bool have;

        public PenView() { Height = 280; }

        public void Update(PenState p)
        {
            bool changed = !have || p.Stamp != pen.Stamp;
            pen = p; have = true;
            if (p.Contact && p.Stamp != 0) trail.Add((new Point(p.Nx, p.Ny), p.Out, Environment.TickCount64));
            trail.RemoveAll(t => Environment.TickCount64 - t.T > 2500);
            if (changed || trail.Count > 0) InvalidateVisual();
        }

        protected override void OnRender(DrawingContext dc)
        {
            double dpi = VisualTreeHelper.GetDpi(this).PixelsPerDip;
            double W = ActualWidth - 70, H = ActualHeight;
            double w = Math.Min(W, H * Aspect), h = w / Aspect;
            var r = new Rect((W - w) / 2, (H - h) / 2, w, h);
            dc.DrawRoundedRectangle(Pal.B(Colors.Black, 0x40), Pal.P(Colors.White, 1, 0x20), r, 10, 10);
            for (int i = 1; i < 8; i++)
            {
                var gp = new Pen(Pal.Grid, 1);
                dc.DrawLine(gp, new Point(r.X + r.Width * i / 8, r.Y), new Point(r.X + r.Width * i / 8, r.Bottom));
                dc.DrawLine(gp, new Point(r.X, r.Y + r.Height * i / 8), new Point(r.Right, r.Y + r.Height * i / 8));
            }
            Point Map(Point n) => new(r.X + Math.Clamp(n.X, 0, 1) * r.Width, r.Y + Math.Clamp(n.Y, 0, 1) * r.Height);
            long now = Environment.TickCount64;
            for (int i = 1; i < trail.Count; i++)
            {
                if (trail[i].T - trail[i - 1].T > 60) continue; // separate strokes
                byte alpha = (byte)Math.Clamp(255 - (now - trail[i].T) / 10, 0, 255);
                dc.DrawLine(Pal.P(pen.Eraser ? Color.FromRgb(0xFF, 0x73, 0x66) : Pal.Accent, 1 + trail[i].W * 7, alpha), Map(trail[i - 1].P), Map(trail[i].P));
            }
            if (have && (pen.InRange || pen.Contact))
            {
                var c = Map(new Point(pen.Nx, pen.Ny));
                double rad = pen.Contact ? 4 + pen.Out * 10 : 5 + pen.Z * 22;
                dc.DrawEllipse(null, Pal.P(Colors.White, 1.5, (byte)(pen.Contact ? 255 : 200 - pen.Z * 120)), c, rad, rad);
                dc.DrawEllipse(Brushes.White, null, c, 2, 2);
                // tilt: where the pen's top points
                var tv = new Vector(Math.Tan(pen.TiltX * Math.PI / 180), Math.Tan(pen.TiltY * Math.PI / 180));
                if (tv.Length > 0.05) { tv *= 26 / Math.Max(1, tv.Length); dc.DrawLine(Pal.P(Pal.Accent2, 2), c, c + tv); }
            }
            else dc.DrawText(Pal.T(have ? "Pen out of range" : "Waiting for the iPad…", 13, Pal.Text, dpi), new Point(r.X + 16, r.Y + 14));

            // pressure meter
            var mr = new Rect(ActualWidth - 46, 10, 14, H - 40);
            dc.DrawRoundedRectangle(Pal.B(Colors.White, 0x14), null, mr, 7, 7);
            double v = have && pen.Contact ? pen.Out : 0;
            var fill = new LinearGradientBrush(Pal.Accent2, Pal.Accent, 90); fill.Freeze();
            if (v > 0) dc.DrawRoundedRectangle(fill, null, new Rect(mr.X, mr.Bottom - mr.Height * v, mr.Width, mr.Height * v), 7, 7);
            dc.DrawText(Pal.T($"{v * 100:0}%", 11, Pal.Text, dpi), new Point(mr.X - 6, mr.Bottom + 6));
        }
    }

    /// <summary>Monitor layout. Click a monitor to map the tablet to it, or drag to draw a custom region.</summary>
    public sealed class MonitorMap : FrameworkElement
    {
        public List<Rect> Monitors = new();   // virtual-desktop px, primary first (same order as the engine)
        public int Selected;                   // -1 all, -2 custom
        public Rect Region;
        public bool RegionMode;
        public event Action? Changed;
        public void Commit() => Changed?.Invoke();
        Point? dragStart;

        public MonitorMap()
        {
            Height = 220; Cursor = Cursors.Hand;
            var screens = System.Windows.Forms.Screen.AllScreens.OrderByDescending(s => s.Primary).ToList();
            foreach (var s in screens) Monitors.Add(new Rect(s.Bounds.X, s.Bounds.Y, s.Bounds.Width, s.Bounds.Height));
        }

        Rect All => Monitors.Aggregate(Rect.Empty, (a, b) => Rect.Union(a, b));
        double Scale => Math.Min((ActualWidth - 20) / All.Width, (ActualHeight - 20) / All.Height);
        Point Off => new((ActualWidth - All.Width * Scale) / 2 - All.X * Scale, (ActualHeight - All.Height * Scale) / 2 - All.Y * Scale);
        Rect ToView(Rect r) => new(r.X * Scale + Off.X, r.Y * Scale + Off.Y, r.Width * Scale, r.Height * Scale);
        Point ToVirtual(Point p) => new((p.X - Off.X) / Scale, (p.Y - Off.Y) / Scale);

        protected override void OnRender(DrawingContext dc)
        {
            if (Monitors.Count == 0) return;
            double dpi = VisualTreeHelper.GetDpi(this).PixelsPerDip;
            dc.DrawRectangle(Brushes.Transparent, null, new Rect(0, 0, ActualWidth, ActualHeight));
            for (int i = 0; i < Monitors.Count; i++)
            {
                var v = ToView(Monitors[i]); v.Inflate(-3, -3);
                bool sel = Selected == i || Selected == -1;
                var fill = sel && !RegionMode ? new LinearGradientBrush(Color.FromArgb(0x70, Pal.Accent.R, Pal.Accent.G, Pal.Accent.B), Color.FromArgb(0x70, Pal.Accent2.R, Pal.Accent2.G, Pal.Accent2.B), 45) : (Brush)Pal.B(Colors.White, 0x12);
                dc.DrawRoundedRectangle(fill, Pal.P(sel && !RegionMode ? Pal.Accent : Colors.White, sel && !RegionMode ? 2 : 1, 0xA0), v, 8, 8);
                var t = Pal.T($"{i + 1}", 22, Brushes.White, dpi); t.SetFontWeight(FontWeights.SemiBold);
                dc.DrawText(t, new Point(v.X + v.Width / 2 - t.Width / 2, v.Y + v.Height / 2 - t.Height / 2 - 8));
                var d = Pal.T($"{Monitors[i].Width}×{Monitors[i].Height}{(i == 0 ? " · primary" : "")}", 11, Pal.Text, dpi);
                dc.DrawText(d, new Point(v.X + v.Width / 2 - d.Width / 2, v.Y + v.Height / 2 + 10));
            }
            if (Selected == -2 || RegionMode)
            {
                var rv = ToView(Region);
                dc.DrawRectangle(Pal.B(Pal.Accent, 0x50), Pal.P(Pal.Accent, 2), rv);
                var d = Pal.T($"{Region.Width:0}×{Region.Height:0}", 11, Brushes.White, dpi);
                dc.DrawText(d, new Point(rv.X + 6, rv.Y + 4));
            }
        }

        protected override void OnMouseDown(MouseButtonEventArgs e)
        {
            var p = e.GetPosition(this);
            if (RegionMode) { dragStart = p; CaptureMouse(); return; }
            var vp = ToVirtual(p);
            for (int i = 0; i < Monitors.Count; i++) if (Monitors[i].Contains(vp)) { Selected = i; InvalidateVisual(); Changed?.Invoke(); return; }
        }
        protected override void OnMouseMove(MouseEventArgs e)
        {
            if (dragStart is not Point s) return;
            var a = ToVirtual(s); var b = ToVirtual(e.GetPosition(this));
            Region = new Rect(Math.Round(Math.Min(a.X, b.X)), Math.Round(Math.Min(a.Y, b.Y)), Math.Round(Math.Abs(a.X - b.X)), Math.Round(Math.Abs(a.Y - b.Y)));
            Selected = -2; InvalidateVisual();
        }
        protected override void OnMouseUp(MouseButtonEventArgs e)
        {
            if (dragStart == null) return;
            dragStart = null; ReleaseMouseCapture();
            if (Region.Width >= 32 && Region.Height >= 32) Changed?.Invoke();
        }
    }

    public sealed class Sparkline : FrameworkElement
    {
        readonly Queue<double> v = new();
        public Sparkline() { Height = 46; }
        public void Push(double x) { v.Enqueue(x); while (v.Count > 90) v.Dequeue(); InvalidateVisual(); }
        protected override void OnRender(DrawingContext dc)
        {
            if (v.Count < 2) return;
            double max = Math.Max(10, v.Max() * 1.2), w = ActualWidth, h = ActualHeight;
            var arr = v.ToArray();
            var geo = new StreamGeometry();
            using (var g = geo.Open())
            {
                g.BeginFigure(new Point(0, h), true, true);
                for (int i = 0; i < arr.Length; i++) g.LineTo(new Point(w * i / 89.0, h - arr[i] / max * h), true, true);
                g.LineTo(new Point(w * (arr.Length - 1) / 89.0, h), true, true);
            }
            var fill = new LinearGradientBrush(Color.FromArgb(0x60, Pal.Accent.R, Pal.Accent.G, Pal.Accent.B), Color.FromArgb(0, Pal.Accent.R, Pal.Accent.G, Pal.Accent.B), 90);
            dc.DrawGeometry(fill, null, geo);
            for (int i = 1; i < arr.Length; i++) dc.DrawLine(Pal.P(Pal.Accent, 1.5), new Point(w * (i - 1) / 89.0, h - arr[i - 1] / max * h), new Point(w * i / 89.0, h - arr[i] / max * h));
        }
    }

    /// <summary>Ghost ring preview, same look as the on-screen overlay.</summary>
    public sealed class GhostPreview : FrameworkElement
    {
        public Color Ring = Colors.White; public double Size = 1, Opacity_ = 1;
        public GhostPreview() { Width = 120; Height = 120; }
        protected override void OnRender(DrawingContext dc)
        {
            dc.DrawRoundedRectangle(new LinearGradientBrush(Color.FromRgb(0x30, 0x36, 0x44), Color.FromRgb(0x1A, 0x1E, 0x26), 45), null, new Rect(0, 0, ActualWidth, ActualHeight), 12, 12);
            var c = new Point(ActualWidth / 2, ActualHeight / 2);
            double r = 12 * Size;
            dc.PushOpacity(Opacity_);
            dc.DrawEllipse(null, Pal.P(Colors.Black, 4, 0x70), c, r, r);
            dc.DrawEllipse(null, Pal.P(Ring, 1.6), c, r, r);
            dc.DrawEllipse(Brushes.White, null, c, 1.3, 1.3);
            dc.Pop();
        }
    }
}
