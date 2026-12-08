using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Windows.Threading;

namespace Pero.Core
{
    public sealed class ExpressKey
    {
        public string Label = "Key";
        public string Action = "none";
    }

    /// <summary>
    /// All settings, stored in %APPDATA%\Pero\pero.ini ([pero] section) which the engine reads too.
    /// Values are kept as strings so keys this version doesn't know survive a round trip.
    /// Every change is saved (debounced) and the engine is told to reload.
    /// </summary>
    public sealed class Settings
    {
        public static string Dir => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "Pero");
        public static string FilePath => Path.Combine(Dir, "pero.ini");

        readonly Dictionary<string, string> v = new(StringComparer.OrdinalIgnoreCase);
        readonly DispatcherTimer saveTimer;
        public event Action? Saved;
        public event Action? Changed;

        public Settings()
        {
            saveTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(120) };
            saveTimer.Tick += (_, _) => { saveTimer.Stop(); Save(); };
            Load();
        }

        public void Load()
        {
            v.Clear();
            if (!File.Exists(FilePath)) return;
            bool inSection = false;
            foreach (var raw in File.ReadAllLines(FilePath)) // detects UTF-16 BOM
            {
                var line = raw.Trim();
                if (line.StartsWith("[")) { inSection = line.Equals("[pero]", StringComparison.OrdinalIgnoreCase); continue; }
                if (!inSection) continue;
                int eq = line.IndexOf('='); if (eq <= 0) continue;
                v[line[..eq].Trim()] = line[(eq + 1)..];
            }
        }

        public void Save()
        {
            Directory.CreateDirectory(Dir);
            var sb = new StringBuilder("[pero]\r\n");
            foreach (var kv in v.OrderBy(k => k.Key, StringComparer.OrdinalIgnoreCase)) sb.Append(kv.Key).Append('=').Append(kv.Value).Append("\r\n");
            // UTF-16 LE with BOM: GetPrivateProfileStringW in the engine reads non-ASCII labels correctly
            File.WriteAllText(FilePath, sb.ToString(), new UnicodeEncoding(false, true));
            Saved?.Invoke();
        }

        void Touch() { saveTimer.Stop(); saveTimer.Start(); Changed?.Invoke(); }

        public string Str(string k, string d = "") => v.TryGetValue(k, out var s) ? s : d;
        public void SetStr(string k, string s) { if (Str(k, "\u0001") == s) return; v[k] = s.Replace("\r", " ").Replace("\n", " "); Touch(); }
        public int Int(string k, int d) => int.TryParse(Str(k), NumberStyles.Integer, CultureInfo.InvariantCulture, out var i) ? i : d;
        public void SetInt(string k, int i) => SetStr(k, i.ToString(CultureInfo.InvariantCulture));
        public double Num(string k, double d) => double.TryParse(Str(k), NumberStyles.Float, CultureInfo.InvariantCulture, out var x) ? x : d;
        public void SetNum(string k, double x) => SetStr(k, x.ToString("0.####", CultureInfo.InvariantCulture));
        public bool Bool(string k, bool d) => v.ContainsKey(k) ? Str(k) != "0" : d;
        public void SetBool(string k, bool b) => SetStr(k, b ? "1" : "0");

        // ---- typed accessors with the engine's defaults
        public static readonly (string Key, string Label, string Default)[] Triggers =
        {
            ("pencil.doubleTap", "Pencil double-tap", "eraser"),
            ("pencil.squeeze", "Pencil Pro squeeze (hold)", "barrel"),
            ("gesture.tap2", "Two-finger tap", "keys:ctrl+z"),
            ("gesture.tap3", "Three-finger tap", "keys:ctrl+shift+z"),
            ("gesture.tap4", "Four-finger tap", "none"),
            ("gesture.longPress", "Long press (hold)", "mouse:right"),
        };
        public string TriggerAction(string trig) => Str("action." + trig, Triggers.First(t => t.Key == trig).Default);
        public void SetTriggerAction(string trig, string a) => SetStr("action." + trig, a);

        public static readonly ExpressKey[] DefaultExpress =
        {
            new() { Label = "Undo", Action = "keys:ctrl+z" }, new() { Label = "Redo", Action = "keys:ctrl+shift+z" },
            new() { Label = "Brush", Action = "keys:b" }, new() { Label = "Eraser", Action = "keys:e" },
            new() { Label = "Pan", Action = "keys:space" }, new() { Label = "Ctrl", Action = "keys:ctrl" },
            new() { Label = "Shift", Action = "keys:shift" }, new() { Label = "Alt", Action = "keys:alt" },
            new() { Label = "Size -", Action = "keys:[" }, new() { Label = "Size +", Action = "keys:]" },
        };

        public List<ExpressKey> Express
        {
            get
            {
                int n = Int("express.count", -1);
                if (n < 0) return DefaultExpress.Select(e => new ExpressKey { Label = e.Label, Action = e.Action }).ToList();
                return Enumerable.Range(0, Math.Min(n, 32)).Select(i => new ExpressKey { Label = Str($"express.{i}.label", "Key"), Action = Str($"express.{i}.action", "none") }).ToList();
            }
            set
            {
                foreach (var k in v.Keys.Where(k => k.StartsWith("express.") && k != "express.count").ToList()) v.Remove(k);
                for (int i = 0; i < value.Count; i++) { v[$"express.{i}.label"] = value[i].Label; v[$"express.{i}.action"] = value[i].Action; }
                SetInt("express.count", value.Count);
                Touch();
            }
        }

        public void ResetAll() { v.Clear(); Touch(); }
    }
}
