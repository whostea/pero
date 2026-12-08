using System;
using System.Collections.Generic;
using System.Linq;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using Pero.Core;

namespace Pero.Controls
{
    /// <summary>Kind picker + argument editor for one action string.</summary>
    public sealed class ActionEditor : StackPanel
    {
        readonly Func<string> get; readonly Action<string> set;
        readonly ComboBox kind;
        readonly ContentControl argHost = new();
        string arg;

        public ActionEditor(Func<string> get, Action<string> set, double kindWidth = 210)
        {
            this.get = get; this.set = set;
            Orientation = Orientation.Horizontal;
            var (k, a) = Actions.Split(get()); arg = a;
            kind = new ComboBox { Width = kindWidth };
            foreach (var x in Actions.Kinds) kind.Items.Add(new ComboBoxItem { Content = x.Label, ToolTip = string.IsNullOrEmpty(x.Hint) ? null : x.Hint });
            kind.SelectedIndex = Math.Max(0, Array.FindIndex(Actions.Kinds, x => x.Kind == k));
            kind.SelectionChanged += (_, _) => { arg = DefaultArg(Cur); BuildArg(); Commit(); };
            Children.Add(kind);
            argHost.Margin = new Thickness(8, 0, 0, 0);
            Children.Add(argHost);
            BuildArg();
        }

        string Cur => Actions.Kinds[Math.Max(0, kind.SelectedIndex)].Kind;
        static string DefaultArg(string k) => k switch { "keys" => "ctrl+z", "mouse" => "right", "blender" => "ed.undo", _ => "" };
        void Commit() => set(Actions.Join(Cur, arg));

        void BuildArg()
        {
            switch (Cur)
            {
                case "keys":
                    argHost.Content = new ShortcutBox(() => arg, v => { arg = v; Commit(); }); break;
                case "mouse":
                    var opts = new[] { "left", "right", "middle" };
                    argHost.Content = UI.Combo(new[] { "Left", "Right", "Middle" }, () => Math.Max(0, Array.IndexOf(opts, arg)), i => { arg = opts[i]; Commit(); }, 130); break;
                case "blender":
                case "text":
                case "run":
                    argHost.Content = UI.Input(() => arg, v => { arg = v; Commit(); }, 200,
                        Cur == "blender" ? "bpy.ops id, e.g. ed.undo, view3d.view_selected, sculpt.symmetrize" : Cur == "run" ? "path or URL" : "text to type"); break;
                default: argHost.Content = null; break;
            }
        }
    }

    /// <summary>Click, then press a key combination. Modifier-only shortcuts (hold Ctrl) work too.</summary>
    public sealed class ShortcutBox : Border
    {
        readonly Func<string> get; readonly Action<string> set;
        readonly TextBlock text = new() { VerticalAlignment = VerticalAlignment.Center, FontSize = 13 };
        bool recording; readonly HashSet<string> mods = new(); bool gotKey;

        public ShortcutBox(Func<string> get, Action<string> set)
        {
            this.get = get; this.set = set;
            Width = 200; Height = 32; CornerRadius = new CornerRadius(8); Padding = new Thickness(10, 0, 10, 0);
            BorderThickness = new Thickness(1); Focusable = true; Cursor = Cursors.Hand;
            Child = text; Paint();
            MouseLeftButtonDown += (_, e) => { recording = true; mods.Clear(); gotKey = false; Focus(); Keyboard.Focus(this); Paint(); e.Handled = true; };
            LostKeyboardFocus += (_, _) => { recording = false; Paint(); };
            PreviewKeyDown += OnKeyDown;
            PreviewKeyUp += OnKeyUp;
        }

        void Paint()
        {
            Background = recording ? new SolidColorBrush(Color.FromArgb(0x33, 0x5A, 0xA0, 0xFF)) : new SolidColorBrush(Color.FromArgb(0x1A, 255, 255, 255));
            BorderBrush = recording ? UI.Res("Accent") : UI.Res("Border");
            text.Text = recording ? (mods.Count > 0 ? Actions.PrettyKeys(string.Join("+", Order(mods))) + " + …" : "Press keys…") : Actions.PrettyKeys(get());
            text.Foreground = recording ? UI.Res("Text") : UI.Res("Text");
        }

        static IEnumerable<string> Order(IEnumerable<string> m) => new[] { "ctrl", "shift", "alt", "win" }.Where(m.Contains);

        static string? ModName(Key k) => k switch
        {
            Key.LeftCtrl or Key.RightCtrl => "ctrl", Key.LeftShift or Key.RightShift => "shift",
            Key.LeftAlt or Key.RightAlt => "alt", Key.LWin or Key.RWin => "win", _ => null,
        };

        static string? KeyName(Key k)
        {
            if (k >= Key.A && k <= Key.Z) return ((char)('a' + (k - Key.A))).ToString();
            if (k >= Key.D0 && k <= Key.D9) return ((char)('0' + (k - Key.D0))).ToString();
            if (k >= Key.NumPad0 && k <= Key.NumPad9) return "num" + (k - Key.NumPad0);
            if (k >= Key.F1 && k <= Key.F24) return "f" + (k - Key.F1 + 1);
            return k switch
            {
                Key.Space => "space", Key.Tab => "tab", Key.Escape => "esc", Key.Enter => "enter", Key.Back => "backspace",
                Key.Delete => "delete", Key.Insert => "insert", Key.Home => "home", Key.End => "end", Key.PageUp => "pageup", Key.PageDown => "pagedown",
                Key.Up => "up", Key.Down => "down", Key.Left => "left", Key.Right => "right",
                Key.OemOpenBrackets => "[", Key.OemCloseBrackets => "]", Key.OemMinus => "-", Key.OemPlus => "=",
                Key.OemComma => ",", Key.OemPeriod => ".", Key.OemQuestion => "/", Key.OemSemicolon => ";", Key.OemQuotes => "'",
                Key.OemPipe or Key.OemBackslash => "\\", Key.OemTilde => "`", Key.Add => "numplus", Key.Subtract => "numminus",
                _ => null,
            };
        }

        void OnKeyDown(object s, KeyEventArgs e)
        {
            if (!recording) return;
            e.Handled = true;
            var k = e.Key == Key.System ? e.SystemKey : e.Key;
            if (ModName(k) is string m) { mods.Add(m); Paint(); return; }
            if (k == Key.Escape && mods.Count == 0) { recording = false; Paint(); return; }
            var name = KeyName(k); if (name == null) return;
            gotKey = true;
            set(string.Join("+", Order(mods).Append(name)));
            recording = false; Paint();
        }

        void OnKeyUp(object s, KeyEventArgs e)
        {
            if (!recording) return;
            e.Handled = true;
            var k = e.Key == Key.System ? e.SystemKey : e.Key;
            if (ModName(k) != null && !gotKey && mods.Count > 0)
            {
                set(string.Join("+", Order(mods))); // e.g. just "ctrl" or "shift+alt": held while the button is held
                recording = false; Paint();
            }
        }
    }
}
