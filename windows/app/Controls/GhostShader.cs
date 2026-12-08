using System;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using Pero.Core;

namespace Pero.Controls
{
    /// <summary>
    /// C# twin of the engine's ghost "shader" (ghostShadeRows in windows/host.cpp), so the settings preview shows
    /// exactly what appears on screen. Keep the two in sync when changing the look.
    /// Output: premultiplied BGRA, the same format UpdateLayeredWindow and WPF's Pbgra32 use.
    /// </summary>
    public sealed class GhostLook
    {
        public int Style = 2;              // 0 classic ring, 1 rich (glow + tilt), 2 natural (iPadOS-like)
        public double Scale = 1;
        public double Z = 0.5;             // hover distance 0..1
        public bool Tilt = true; public double Alt = 0.8, Az = 0.4;
        public bool Eraser, Anim = true, ShowTilt = true;
        public uint ColA = 0xFFFFFF, ColB = 0xA07BFF, EraserCol = 0xFF7366;
        public double Opacity = 1, Time;
    }

    public static class GhostShader
    {
        struct Rgb { public float R, G, B; public Rgb(float r, float g, float b) { R = r; G = g; B = b; } }
        static Rgb Of(uint c) => new(((c >> 16) & 255) / 255f, ((c >> 8) & 255) / 255f, (c & 255) / 255f);
        static Rgb Mix(Rgb a, Rgb b, float t) => new(a.R + (b.R - a.R) * t, a.G + (b.G - a.G) * t, a.B + (b.B - a.B) * t);
        static float Sat(float v) => v < 0 ? 0 : v > 1 ? 1 : v;
        static float Smooth(float e0, float e1, float x) { float t = Sat((x - e0) / (e1 - e0)); return t * t * (3 - 2 * t); }
        static float Seg(float px, float py, float ax, float ay, float bx, float by, out float t)
        {
            float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
            t = l2 > 0 ? Sat(((px - ax) * dx + (py - ay) * dy) / l2) : 0;
            float ex = px - ax - dx * t, ey = py - ay - dy * t; return MathF.Sqrt(ex * ex + ey * ey);
        }
        // two circles (r1 at the origin, r2 at distance h along +u) joined by their tangents: disc -> rounded arrow
        static float UnevenCapsule(float u, float v, float r1, float r2, float h)
        {
            v = MathF.Abs(v);
            if (h < 1e-3f) return MathF.Sqrt(u * u + v * v) - Math.Max(r1, r2);
            float b = (r1 - r2) / h, a = MathF.Sqrt(Math.Max(0f, 1 - b * b));
            float k = a * u - b * v;
            if (k < 0) return MathF.Sqrt(u * u + v * v) - r1;
            if (k > a * h) return MathF.Sqrt((u - h) * (u - h) + v * v) - r2;
            return a * v + b * u - r1;
        }
        struct Px
        {
            public float R, G, B, A;
            public void Over(Rgb c, float al) { if (al <= 0) return; if (al > 1) al = 1; float k = 1 - al; R = c.R * al + R * k; G = c.G * al + G * k; B = c.B * al + B * k; A = al + A * k; }
        }

        public static int CanvasSize(GhostLook L) => ((int)Math.Ceiling(L.Style == 0 ? 24 * L.Scale : L.Style == 2 ? 48 * L.Scale + 4 : (20 + 3.5 + 50 + 6 + 18) * L.Scale) * 2) | 1;

        public static void Shade(uint[] px, int size, GhostLook L)
        {
            float s = (float)L.Scale, c = size * 0.5f, zc = Sat((float)L.Z), near = 1 - zc;
            Rgb A = Of(L.Eraser ? L.EraserCol : L.ColA), B = Of(L.Eraser ? L.EraserCol : L.ColB);
            if (L.Eraser) B = Mix(B, new Rgb(1, 1, 1), 0.35f);
            Rgb white = new(1, 1, 1), black = new(0, 0, 0);
            float op = (float)L.Opacity;

            if (L.Style == 0)
            {
                float R0 = (4f + 14f * zc) * s;
                for (int j = 0; j < size; j++) for (int i = 0; i < size; i++)
                {
                    float x = i + 0.5f - c, y = j + 0.5f - c, d = MathF.Sqrt(x * x + y * y);
                    var o = new Px();
                    o.Over(black, Math.Max(0f, 1f - MathF.Abs(d - R0) / (2.2f * Math.Max(1f, s * 0.7f))) * 0.55f);
                    o.Over(A, Sat(1f - MathF.Abs(d - R0) / (0.9f * Math.Max(1f, s * 0.6f))));
                    o.Over(white, Sat(1f - d / (1.3f * Math.Max(1f, s * 0.6f))) * 0.9f);
                    px[j * size + i] = Pack(o, op);
                }
                return;
            }

            if (L.Style == 2) // natural (default): one glass shape that morphs from a disc into a rounded arrow as the Pencil leans
            {
                float Rd = (5.5f + 3.5f * zc) * s, fadeIn = 0.5f + 0.5f * near;
                float ndx = MathF.Cos((float)L.Az), ndy = MathF.Sin((float)L.Az);
                float nlean = L.Tilt && L.ShowTilt ? Sat(MathF.Cos((float)L.Alt) / MathF.Cos(0.30f)) : 0;
                float e = Sat((nlean - 0.04f) / 0.96f);
                float r1 = Rd + (1.35f * s - Rd) * Smooth(0, 0.55f, e), r2 = Rd * (1 - 0.10f * e);
                float h = Math.Max(24 * s * e, (r2 - r1) * 1.05f);
                Rgb tint = Mix(white, Of(L.ColA), 0.45f), erz = Mix(white, Of(L.EraserCol), 0.6f);
                float sigSh = 2.4f * s * (1 + 0.8f * zc), rw = Math.Max(1.3f, 0.95f * s);
                float dotA = 1 - Smooth(0.04f, 0.22f, e), rdot = Math.Max(1.1f, 0.75f * s);
                const float lx = -0.45f, ly = -0.89f;
                float maxRn = h + r2 + 4 * sigSh;
                for (int j = 0; j < size; j++)
                {
                    float y = j + 0.5f - c;
                    for (int i = 0; i < size; i++)
                    {
                        float x = i + 0.5f - c, d0 = MathF.Sqrt(x * x + y * y);
                        if (d0 > maxRn) { px[j * size + i] = 0; continue; }
                        float u = x * ndx + y * ndy, v = -x * ndy + y * ndx;
                        float d = UnevenCapsule(u, v, r1, r2, h);
                        var o = new Px();
                        float ys = y - 0.9f * s;
                        float dsh = UnevenCapsule(x * ndx + ys * ndy, -x * ndy + ys * ndx, r1, r2, h);
                        if (L.Eraser) dsh = MathF.Abs(dsh + rw * 0.5f) - rw * 0.5f;
                        dsh = Math.Max(0f, dsh);
                        o.Over(black, 0.20f * MathF.Exp(-dsh * dsh / (sigSh * sigSh)) * fadeIn);
                        if (!L.Eraser)
                        {
                            float cov = Sat(0.5f - d), t = Sat(u / (h + r2));
                            o.Over(Mix(tint, white, 0.45f * t), (0.56f - 0.30f * t * e) * cov * fadeIn);
                            o.Over(white, 0.10f * Smooth(-3.2f * s, 0, d) * cov * fadeIn);
                            float uc = Math.Min(Math.Max(u, 0f), h), nu = u - uc, nl = Math.Max(1e-3f, MathF.Sqrt(nu * nu + v * v));
                            float nx = (nu * ndx - v * ndy) / nl, ny = (nu * ndy + v * ndx) / nl;
                            float spec = 0.35f + 0.65f * Sat(0.5f + 0.5f * (nx * lx + ny * ly));
                            o.Over(black, 0.30f * Sat(1 - MathF.Abs(d - 0.5f)) * fadeIn);
                            o.Over(white, 0.80f * spec * Sat(1 - MathF.Abs(d + 0.7f)) * fadeIn);
                        }
                        else
                        {
                            o.Over(black, 0.32f * Sat(1 - MathF.Abs(d - 0.6f)) * fadeIn);
                            o.Over(erz, 0.95f * Sat(0.5f - d) * Sat(0.5f + d + rw) * fadeIn);
                            o.Over(black, 0.32f * Sat(1 - MathF.Abs(d + rw + 0.6f)) * fadeIn);
                        }
                        if (dotA > 0)
                        {
                            o.Over(white, 0.9f * Sat(rdot + 1.5f - d0) * dotA * fadeIn);
                            o.Over(new Rgb(0.11f, 0.11f, 0.12f), Sat(rdot - d0 + 0.5f) * dotA);
                        }
                        px[j * size + i] = Pack(o, op);
                    }
                }
                return;
            }

            float Rmax = 20 * s, R = (5 + 15 * zc) * s, ringW = (1.1f + 0.5f * near) * s;
            float dirx = MathF.Cos((float)L.Az), diry = MathF.Sin((float)L.Az);
            float lean = L.Tilt && L.ShowTilt ? Sat(MathF.Cos((float)L.Alt) / MathF.Cos(0.30f)) : 0;
            bool beam = lean > 0.06f;
            float bStart = R + 3.5f * s, bLen = 50 * s * lean, bEnd = bStart + bLen;
            float w0 = 2.4f * s, w1 = 0.8f * s, sp = 11f * s, chevH = 4.2f * s, chevW = 1.05f * s;
            float time = (float)L.Time;
            float phase = L.Anim ? (time * 26f * s) % sp : 0;
            float glowK = (0.42f + 0.45f * near) * (L.Eraser ? 0.8f : 1f);
            float sigG = 5.5f * s, sigS = 2.6f * s, reach = 3 * sigG;
            float spin = L.Anim ? time * 1.1f : 0;
            float capX = dirx * (bEnd + 2.5f * s), capY = diry * (bEnd + 2.5f * s);
            float retBase = beam ? (float)L.Az + 0.7854f : spin * 0.35f;
            var retC = new float[4]; var retS = new float[4];
            for (int k = 0; k < 4; k++) { retC[k] = MathF.Cos(retBase + k * 1.5708f); retS[k] = MathF.Sin(retBase + k * 1.5708f); }
            float aTip = R + ringW + 1.6f * s, aBase = aTip + 4.6f * s, aHalf = 2.7f * s;
            float ringZone = Math.Max(Rmax + 2 * s, aBase) + reach, tickStep = MathF.PI * 2 / 24;

            for (int j = 0; j < size; j++)
            {
                float y = j + 0.5f - c;
                for (int i = 0; i < size; i++)
                {
                    float x = i + 0.5f - c, d = MathF.Sqrt(x * x + y * y);
                    float tb = 0, beamRaw = beam ? Seg(x, y, dirx * bStart, diry * bStart, capX, capY, out tb) : 1e9f;
                    if (d > ringZone && beamRaw > reach + w0 + 3 * s) { px[j * size + i] = 0; continue; }
                    float th = MathF.Atan2(y, x);
                    float dRing = MathF.Abs(d - R) - ringW, dDot = d - 1.7f * s;
                    float u = x * dirx + y * diry, v = -x * diry + y * dirx;
                    float dBeam = 1e9f;
                    if (beam) { float raw = Seg(x, y, dirx * bStart, diry * bStart, dirx * bEnd, diry * bEnd, out tb); dBeam = raw - (w0 + (w1 - w0) * tb); }
                    float dCap = beam ? MathF.Abs(MathF.Sqrt((x - capX) * (x - capX) + (y - capY) * (y - capY)) - 2.3f * s) - 0.75f * s : 1e9f;
                    float dArr = 1e9f;
                    for (int k = 0; k < 4; k++)
                    {
                        float rr = x * retC[k] + y * retS[k], tt = MathF.Abs(-x * retS[k] + y * retC[k]);
                        float hw = aHalf * Sat((rr - aTip) / (aBase - aTip));
                        dArr = Math.Min(dArr, Math.Max(Math.Max(aTip - rr, rr - aBase), (tt - hw) * 0.86f));
                    }
                    float dRingAll = Math.Min(dRing, dDot), dBeamAll = Math.Min(dBeam, dCap);
                    float dAll = Math.Min(Math.Min(dRingAll, dBeamAll), dArr);

                    float gt = 0.5f + 0.5f * MathF.Sin(th + spin);
                    Rgb ringCol = Mix(A, B, gt), beamCol = Mix(A, B, tb);
                    float lit = beam ? 0.55f + 0.45f * (x * dirx + y * diry) / Math.Max(d, 1e-3f) : 1f;
                    var o = new Px();
                    float ds = Math.Max(0f, dAll);
                    o.Over(black, 0.4f * MathF.Exp(-ds * ds / (sigS * sigS)));
                    float gR = MathF.Exp(-Math.Max(0f, dRingAll) / sigG) * lit, gB = beam ? MathF.Exp(-Math.Max(0f, dBeamAll) / sigG) * 0.9f : 0;
                    float gSum = gR + gB;
                    if (gSum > 1e-4f) o.Over(Mix(ringCol, beamCol, gB / gSum), glowK * Math.Min(1f, gSum) * (1 - Smooth(reach * 0.6f, reach, ds)));
                    {
                        float a = MathF.Round(th / tickStep) * tickStep, ca = MathF.Cos(a), sa = MathF.Sin(a);
                        float rr = x * ca + y * sa, tt = MathF.Abs(-x * sa + y * ca);
                        float dt = Math.Max(MathF.Abs(rr - Rmax) - 1.3f * s, tt - 0.45f * s);
                        o.Over(Mix(ringCol, white, 0.4f), 0.32f * Sat(0.5f - dt) * (0.3f + 0.7f * zc));
                    }
                    float cov = Sat(0.5f - dRing);
                    if (L.Eraser) cov *= Smooth(-0.25f, 0.25f, MathF.Sin(th * 9f + spin * 2f));
                    o.Over(Mix(ringCol, white, 0.25f * lit), cov * (0.55f + 0.45f * lit));
                    o.Over(Mix(ringCol, white, 0.55f), Sat(0.5f - dArr) * (0.65f + 0.35f * near));
                    if (beam)
                    {
                        o.Over(beamCol, Sat(0.5f - dBeam) * (0.9f - 0.45f * tb));
                        float uu = u - bStart;
                        if (uu > 0 && uu < bLen && bLen > sp * 1.2f && MathF.Abs(v) < chevH + 2)
                        {
                            float w = (uu + phase) % sp; if (w < 0) w += sp;
                            float cu = w - sp * 0.5f;
                            float dc = Math.Min(Seg(cu, v, -chevH * 0.5f, 0, chevH * 0.5f, chevH, out _), Seg(cu, v, -chevH * 0.5f, 0, chevH * 0.5f, -chevH, out _)) - chevW;
                            float fade = Smooth(0, 5 * s, uu) * Smooth(0, 8 * s, bLen - uu);
                            o.Over(black, Sat(0.5f - (dc - 0.9f * s)) * fade * 0.35f);
                            o.Over(Mix(beamCol, white, 0.75f), Sat(0.5f - dc) * fade);
                        }
                        o.Over(Mix(B, white, 0.4f), Sat(0.5f - dCap) * 0.85f);
                    }
                    o.Over(black, Sat(0.5f - (d - 2.7f * s)) * 0.55f);
                    o.Over(white, Sat(0.5f - dDot));
                    px[j * size + i] = Pack(o, op);
                }
            }
        }

        static uint Pack(Px o, float op) =>
            ((uint)(Sat(o.A * op) * 255) << 24) | ((uint)(Sat(o.R * op) * 255) << 16) | ((uint)(Sat(o.G * op) * 255) << 8) | (uint)(Sat(o.B * op) * 255);
    }

    /// <summary>
    /// Live ghost preview: the real shader on a half-dark / half-light backdrop. Follows the Pencil when it hovers
    /// over the iPad, otherwise a simulated Pencil circles and leans so every part of the look is visible.
    /// </summary>
    public sealed class GhostPreview : Border
    {
        public readonly GhostLook Look = new();
        public double SizeSetting = 1;
        public bool Live { get; private set; }
        readonly Image img = new() { Stretch = Stretch.None };
        WriteableBitmap? bmp; uint[] buf = Array.Empty<uint>();
        readonly TextBlock caption = new() { FontSize = 11.5 };
        readonly double t0 = Environment.TickCount64 / 1000.0;

        public GhostPreview()
        {
            Width = 300; Height = 240; CornerRadius = new CornerRadius(12); ClipToBounds = true;
            Background = new LinearGradientBrush(new GradientStopCollection {
                new GradientStop(Color.FromRgb(0x1B, 0x1F, 0x28), 0), new GradientStop(Color.FromRgb(0x1B, 0x1F, 0x28), 0.5),
                new GradientStop(Color.FromRgb(0xEE, 0xEE, 0xEA), 0.5), new GradientStop(Color.FromRgb(0xEE, 0xEE, 0xEA), 1) }, new Point(0, 0), new Point(1, 1));
            var g = new Grid(); g.Children.Add(img);
            g.Children.Add(new Border { Child = caption, Background = new SolidColorBrush(Color.FromArgb(0xB0, 0x12, 0x14, 0x1A)), CornerRadius = new CornerRadius(8),
                                        Padding = new Thickness(8, 3, 8, 4), Margin = new Thickness(8), VerticalAlignment = VerticalAlignment.Bottom, HorizontalAlignment = HorizontalAlignment.Left });
            caption.Foreground = new SolidColorBrush(Color.FromArgb(0xD0, 0xFF, 0xFF, 0xFF));
            Child = g;
            RenderOptions.SetBitmapScalingMode(img, BitmapScalingMode.NearestNeighbor);
        }

        /// call ~60 times a second
        public void Tick(PenState pen)
        {
            double t = Environment.TickCount64 / 1000.0 - t0;
            Live = pen.InRange && !pen.Contact && Environment.TickCount64 - pen.Stamp < 400;
            if (Live)
            {
                double tx = Math.Tan(pen.TiltX * Math.PI / 180), ty = Math.Tan(pen.TiltY * Math.PI / 180);
                double h = Math.Sqrt(tx * tx + ty * ty);
                Look.Tilt = h > 1e-3; Look.Az = Math.Atan2(ty, tx); Look.Alt = Math.Atan2(1, h);
                Look.Z = pen.Z; Look.Eraser = pen.Eraser;
                caption.Text = "Live from your Pencil";
            }
            else
            {
                Look.Tilt = true; Look.Az = t * 0.55; Look.Alt = 0.85 + 0.5 * Math.Sin(t * 0.7); Look.Z = 0.5 + 0.45 * Math.Sin(t * 1.25);
                caption.Text = "Hover the Pencil over the iPad to drive this";
            }
            Look.Time = t;
            // the preview is a fixed box: big sizes are shown slightly reduced so the whole ghost stays visible
            var dpi = VisualTreeHelper.GetDpi(this).DpiScaleX;
            Look.Scale = Math.Min(SizeSetting, Look.Style == 2 ? 3.0 : 1.25) * dpi; // natural is compact enough to show at full size
            int size = GhostShader.CanvasSize(Look);
            if (bmp == null || bmp.PixelWidth != size)
            {
                bmp = new WriteableBitmap(size, size, 96 * dpi, 96 * dpi, PixelFormats.Pbgra32, null);
                buf = new uint[size * size]; img.Source = bmp;
            }
            GhostShader.Shade(buf, size, Look);
            bmp.WritePixels(new Int32Rect(0, 0, size, size), buf, size * 4, 0);
        }
    }
}
