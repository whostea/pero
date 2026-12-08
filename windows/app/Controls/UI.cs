using System;
using System.Collections.Generic;
using System.Globalization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;

namespace Pero.Controls
{
    /// <summary>Small builder helpers so pages read like a settings outline.</summary>
    public static class UI
    {
        public static Brush Res(string k) => (Brush)Application.Current.Resources[k];
        public static Style St(string k) => (Style)Application.Current.Resources[k];

        public static TextBlock Text(string s, double size = 13.5, string brush = "Text", FontWeight? weight = null, bool wrap = true)
            => new() { Text = s, FontSize = size, Foreground = Res(brush), FontWeight = weight ?? FontWeights.Normal, TextWrapping = wrap ? TextWrapping.Wrap : TextWrapping.NoWrap };

        public static TextBlock Icon(string glyph, double size = 16, string brush = "Text")
            => new() { Text = glyph, FontFamily = new FontFamily("Segoe Fluent Icons, Segoe MDL2 Assets"), FontSize = size, Foreground = Res(brush), VerticalAlignment = VerticalAlignment.Center };

        public static StackPanel Page(string title, string subtitle, params UIElement[] children)
        {
            var p = new StackPanel { Margin = new Thickness(36, 28, 36, 36), MaxWidth = 980 };
            p.Children.Add(new TextBlock { Text = title, FontSize = 30, FontWeight = FontWeights.SemiBold, FontFamily = (FontFamily)Application.Current.Resources["DisplayFont"], Foreground = Res("Text") });
            p.Children.Add(new TextBlock { Text = subtitle, FontSize = 14, Foreground = Res("TextDim"), Margin = new Thickness(0, 4, 0, 22), TextWrapping = TextWrapping.Wrap });
            foreach (var c in children) p.Children.Add(c);
            return p;
        }

        public static Border Card(string? title, params UIElement[] rows) => Card(title, null, rows);
        public static Border Card(string? title, string? subtitle, params UIElement[] rows)
        {
            var sp = new StackPanel();
            if (title != null)
            {
                sp.Children.Add(new TextBlock { Text = title, FontSize = 15, FontWeight = FontWeights.SemiBold, Foreground = Res("Text"), Margin = new Thickness(0, 0, 0, subtitle == null ? 10 : 2) });
                if (subtitle != null) sp.Children.Add(new TextBlock { Text = subtitle, FontSize = 12.5, Foreground = Res("TextDim"), TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 0, 0, 10) });
            }
            for (int i = 0; i < rows.Length; i++)
            {
                if (i > 0 && rows[i] is Grid && rows[i - 1] is Grid) sp.Children.Add(new Border { Height = 1, Background = new SolidColorBrush(Color.FromArgb(0x14, 255, 255, 255)), Margin = new Thickness(0, 2, 0, 2) });
                sp.Children.Add(rows[i]);
            }
            return new Border
            {
                Background = Res("CardBg"), BorderBrush = Res("Border"), BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(14),
                Padding = new Thickness(20, 16, 20, 16), Margin = new Thickness(0, 0, 0, 14), Child = sp,
            };
        }

        /// label + description on the left, control on the right
        public static Grid Row(string label, string? desc, UIElement control)
        {
            var g = new Grid { Margin = new Thickness(0, 8, 0, 8) };
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var left = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 24, 0) };
            left.Children.Add(Text(label, 13.5));
            if (desc != null) left.Children.Add(Text(desc, 12, "TextDim"));
            g.Children.Add(left);
            if (control is FrameworkElement fe) fe.VerticalAlignment = VerticalAlignment.Center;
            Grid.SetColumn(control, 1); g.Children.Add(control);
            return g;
        }

        public static CheckBox Toggle(Func<bool> get, Action<bool> set)
        {
            var c = new CheckBox { Style = St("Switch"), IsChecked = get() };
            c.Checked += (_, _) => set(true); c.Unchecked += (_, _) => set(false);
            return c;
        }

        public static FrameworkElement Slider(double min, double max, Func<double> get, Action<double> set, string fmt = "0.00", double width = 240, double step = 0)
        {
            var sp = new StackPanel { Orientation = Orientation.Horizontal };
            var s = new Slider { Minimum = min, Maximum = max, Value = get(), Width = width };
            if (step > 0) { s.TickFrequency = step; s.IsSnapToTickEnabled = true; }
            var t = new TextBlock { Width = 52, TextAlignment = TextAlignment.Right, Foreground = Res("TextDim"), FontFamily = (FontFamily)Application.Current.Resources["MonoFont"], FontSize = 12.5, VerticalAlignment = VerticalAlignment.Center, Text = get().ToString(fmt, CultureInfo.InvariantCulture) };
            s.ValueChanged += (_, e) => { t.Text = e.NewValue.ToString(fmt, CultureInfo.InvariantCulture); set(e.NewValue); };
            sp.Children.Add(s); sp.Children.Add(t);
            return sp;
        }

        public static Border Segmented(string[] options, Func<int> get, Action<int> set, string? group = null)
        {
            group ??= Guid.NewGuid().ToString();
            var sp = new StackPanel { Orientation = Orientation.Horizontal };
            for (int i = 0; i < options.Length; i++)
            {
                int idx = i;
                var rb = new RadioButton { Content = options[i], GroupName = group, Style = St("Segment"), IsChecked = get() == i };
                rb.Checked += (_, _) => set(idx);
                sp.Children.Add(rb);
            }
            return new Border { Background = new SolidColorBrush(Color.FromArgb(0x1A, 255, 255, 255)), CornerRadius = new CornerRadius(9), Child = sp, BorderBrush = Res("Border"), BorderThickness = new Thickness(1), HorizontalAlignment = HorizontalAlignment.Left };
        }

        public static ComboBox Combo(string[] options, Func<int> get, Action<int> set, double width = 240)
        {
            var c = new ComboBox { Width = width };
            foreach (var o in options) c.Items.Add(o);
            c.SelectedIndex = Math.Max(0, Math.Min(options.Length - 1, get()));
            c.SelectionChanged += (_, _) => { if (c.SelectedIndex >= 0) set(c.SelectedIndex); };
            return c;
        }

        public static TextBox Input(Func<string> get, Action<string> set, double width = 240, string? placeholder = null)
        {
            var t = new TextBox { Text = get(), Width = width };
            if (placeholder != null) t.ToolTip = placeholder;
            t.TextChanged += (_, _) => set(t.Text);
            return t;
        }

        public static Button Button(string text, Action click, bool accent = false, string? icon = null)
        {
            object content = text;
            if (icon != null)
            {
                var sp = new StackPanel { Orientation = Orientation.Horizontal };
                sp.Children.Add(new TextBlock { Text = icon, FontFamily = new FontFamily("Segoe Fluent Icons, Segoe MDL2 Assets"), FontSize = 13, Margin = new Thickness(0, 0, 8, 0), VerticalAlignment = VerticalAlignment.Center, Foreground = accent ? Brushes.White : Res("Text") });
                sp.Children.Add(new TextBlock { Text = text, VerticalAlignment = VerticalAlignment.Center, Foreground = accent ? Brushes.White : Res("Text") });
                content = sp;
            }
            var b = new Button { Content = content };
            if (accent) b.Style = St("AccentButton");
            b.Click += (_, _) => click();
            return b;
        }

        public static StackPanel HStack(double gap, params UIElement[] items)
        {
            var sp = new StackPanel { Orientation = Orientation.Horizontal };
            for (int i = 0; i < items.Length; i++)
            {
                if (i > 0 && items[i] is FrameworkElement fe) fe.Margin = new Thickness(gap, fe.Margin.Top, fe.Margin.Right, fe.Margin.Bottom);
                sp.Children.Add(items[i]);
            }
            return sp;
        }

        /// restyles an existing pill border in place (for live status)
        public static void SetPill(Border target, string text, string brush)
        {
            var b = (SolidColorBrush)Res(brush);
            target.CornerRadius = new CornerRadius(10); target.Padding = new Thickness(9, 3, 9, 3);
            target.Background = new SolidColorBrush(Color.FromArgb(0x26, b.Color.R, b.Color.G, b.Color.B));
            target.Child = new TextBlock { Text = text, FontSize = 12, Foreground = b, FontWeight = FontWeights.SemiBold };
            target.VerticalAlignment = VerticalAlignment.Center;
        }

        public static Border Pill(string text, string brush)
        {
            var b = (SolidColorBrush)Res(brush);
            return new Border
            {
                CornerRadius = new CornerRadius(10), Padding = new Thickness(9, 3, 9, 3),
                Background = new SolidColorBrush(Color.FromArgb(0x26, b.Color.R, b.Color.G, b.Color.B)),
                Child = new TextBlock { Text = text, FontSize = 12, Foreground = b, FontWeight = FontWeights.SemiBold },
            };
        }
    }
}
