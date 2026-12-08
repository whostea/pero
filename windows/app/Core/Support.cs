using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;

namespace Pero.Core
{
    /// <summary>Action strings understood by the engine: "none", "keys:ctrl+z", "mouse:right", "eraser", ...</summary>
    public static class Actions
    {
        public static readonly (string Kind, string Label, string Hint)[] Kinds =
        {
            ("none", "Nothing", ""),
            ("keys", "Keyboard shortcut", "Held while the button is held, so modifiers work (ctrl, shift, space…)"),
            ("mouse", "Mouse button", "Clicks at the pen position"),
            ("eraser", "Toggle eraser", "Pen becomes an eraser until toggled again"),
            ("eraser-hold", "Eraser while held", ""),
            ("barrel", "Pen barrel button (hold)", "Like the side button of a Wacom pen"),
            ("blender", "Blender operator", "Runs in Blender via Blender Link, e.g. ed.undo or sculpt.brush_stroke"),
            ("text", "Type text", "Types the text as if from the keyboard"),
            ("run", "Open program / file / URL", ""),
        };

        public static (string Kind, string Arg) Split(string a)
        {
            if (string.IsNullOrWhiteSpace(a)) return ("none", "");
            int c = a.IndexOf(':');
            return c < 0 ? (a.Trim().ToLowerInvariant(), "") : (a[..c].Trim().ToLowerInvariant(), a[(c + 1)..]);
        }
        public static string Join(string kind, string arg) => kind is "keys" or "mouse" or "blender" or "text" or "run" ? $"{kind}:{arg}" : kind;
        public static bool HasArg(string kind) => kind is "keys" or "mouse" or "blender" or "text" or "run";

        public static string Describe(string a)
        {
            var (k, arg) = Split(a);
            return k switch
            {
                "none" => "Nothing",
                "keys" => PrettyKeys(arg),
                "mouse" => $"{char.ToUpper(arg.FirstOrDefault('r'))}{(arg.Length > 1 ? arg[1..] : "ight")} click",
                "eraser" => "Toggle eraser",
                "eraser-hold" => "Eraser while held",
                "barrel" => "Barrel button",
                "blender" => $"Blender: {arg}",
                "text" => $"Type “{arg}”",
                "run" => $"Open {Path.GetFileName(arg)}",
                _ => a,
            };
        }
        public static string PrettyKeys(string k) => string.Join(" + ", k.Split('+', StringSplitOptions.RemoveEmptyEntries).Select(p => p.Length == 1 ? p.ToUpperInvariant() : char.ToUpper(p[0]) + p[1..]));
    }

    public static class Autostart
    {
        static string LinkPath => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Startup), "Pero.lnk");
        public static bool Enabled => File.Exists(LinkPath);
        public static void Set(bool on)
        {
            // the old standalone host used its own link name
            try { File.Delete(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Startup), "Pero host.lnk")); } catch { }
            if (!on) { try { File.Delete(LinkPath); } catch { } return; }
            var exe = Environment.ProcessPath ?? Path.Combine(AppContext.BaseDirectory, "Pero.exe");
            var shellType = Type.GetTypeFromProgID("WScript.Shell");
            if (shellType == null) return;
            dynamic shell = Activator.CreateInstance(shellType)!;
            dynamic lnk = shell.CreateShortcut(LinkPath);
            lnk.TargetPath = exe; lnk.Arguments = "--tray"; lnk.WorkingDirectory = Path.GetDirectoryName(exe);
            lnk.Description = "Pero: iPad as a pen tablet"; lnk.Save();
        }
    }

    /// <summary>Finds Blender installs and installs/enables the Pero Link add-on.</summary>
    /// <summary>
    /// Apple Devices (Microsoft Store) ships its USB daemon as a per-user startup task, not a service, so right
    /// after installing it nothing listens on 127.0.0.1:27015 until the next sign-in. We start it ourselves.
    /// </summary>
    public static class AppleUsb
    {
        static long lastTry;
        public static bool Installed => Package() != null;

        static string? Package()
        {
            try
            {
                var root = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Packages");
                return Directory.Exists(root) ? Directory.GetDirectories(root, "AppleInc.AppleDevices_*").Select(Path.GetFileName).FirstOrDefault() : null;
            }
            catch { return null; }
        }

        /// starts AppleMobileDeviceLauncher inside its package (at most once a minute)
        public static void Kick()
        {
            if (Environment.TickCount64 - lastTry < 60000) return;
            lastTry = Environment.TickCount64;
            var pfn = Package(); if (pfn == null) return;
            var script = $"$p = Get-AppxPackage -Name AppleInc.AppleDevices | Select-Object -First 1; " +
                         $"if ($p) {{ Invoke-CommandInDesktopPackage -PackageFamilyName '{pfn}' -AppId App -Command (Join-Path $p.InstallLocation 'AppleMobileDeviceLauncher.exe') }}";
            try
            {
                Process.Start(new ProcessStartInfo("powershell.exe", $"-NoProfile -NonInteractive -WindowStyle Hidden -Command \"{script}\"")
                { CreateNoWindow = true, UseShellExecute = false })?.Dispose();
            }
            catch { }
        }
    }

    public static class BlenderLink
    {
        public sealed class Install
        {
            public string Version = "";      // "4.5"
            public string ConfigDir = "";    // %APPDATA%\Blender Foundation\Blender\4.5
            public string? Exe;              // blender.exe for this version, if found
            public bool AddonInstalled => File.Exists(AddonPath);
            public string AddonPath => Path.Combine(ConfigDir, "scripts", "addons", "pero_link.py");
            public bool AddonUpToDate => AddonInstalled && File.ReadAllText(AddonPath) == AddonSource;
        }

        public static string AddonSource
        {
            get
            {
                using var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("pero_link.py");
                if (s == null) return "";
                using var r = new StreamReader(s); return r.ReadToEnd();
            }
        }

        public static List<Install> Find()
        {
            var res = new List<Install>();
            var root = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "Blender Foundation", "Blender");
            var exes = FindExes();
            if (Directory.Exists(root))
                foreach (var d in Directory.GetDirectories(root).OrderByDescending(x => x))
                {
                    var ver = Path.GetFileName(d);
                    if (!char.IsDigit(ver.FirstOrDefault())) continue;
                    res.Add(new Install { Version = ver, ConfigDir = d, Exe = exes.FirstOrDefault(e => e.Ver == ver).Exe });
                }
            // installed but never started: no config dir yet
            foreach (var (ver, exe) in exes)
                if (!res.Any(r => r.Version == ver)) res.Add(new Install { Version = ver, ConfigDir = Path.Combine(root, ver), Exe = exe });
            return res;
        }

        static List<(string Ver, string Exe)> FindExes()
        {
            var list = new List<(string, string)>();
            var bases = new[] { Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86) }
                .Select(p => Path.Combine(p, "Blender Foundation")).Concat(new[] {
                    Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Programs", "Blender Foundation"), // per-user install
                    Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Steam", "steamapps", "common", "Blender"),
                    @"C:\Program Files (x86)\Steam\steamapps\common\Blender" });
            foreach (var b in bases.Distinct())
            {
                if (!Directory.Exists(b)) continue;
                var candidates = File.Exists(Path.Combine(b, "blender.exe")) ? new[] { b } : Directory.GetDirectories(b);
                foreach (var d in candidates)
                {
                    var exe = Path.Combine(d, "blender.exe"); if (!File.Exists(exe)) continue;
                    // version = the numbered data folder next to blender.exe ("4.5")
                    var ver = Directory.GetDirectories(d).Select(Path.GetFileName).FirstOrDefault(n => n != null && n.Length >= 3 && char.IsDigit(n[0]) && n.Contains('.'));
                    if (ver != null) list.Add((ver, exe));
                }
            }
            return list;
        }

        /// Copies the add-on and, when blender.exe is known, enables it in a background Blender and saves preferences.
        public static string InstallAddon(Install i)
        {
            Directory.CreateDirectory(Path.GetDirectoryName(i.AddonPath)!);
            File.WriteAllText(i.AddonPath, AddonSource);
            if (i.Exe == null) return "Copied. Enable “Pero Link” in Blender › Preferences › Add-ons.";
            var psi = new ProcessStartInfo(i.Exe, "-b --python-expr \"import bpy, addon_utils; addon_utils.enable('pero_link', default_set=True, persistent=True); bpy.ops.wm.save_userpref()\"")
            { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
            using var p = Process.Start(psi)!;
            p.StandardOutput.ReadToEnd();
            p.WaitForExit(60000);
            return p.ExitCode == 0 ? "Installed and enabled. Restart Blender if it is open." : "Copied, but enabling failed — enable it in Preferences › Add-ons.";
        }
    }

    public static class Native
    {
        [DllImport("dwmapi.dll")] static extern int DwmSetWindowAttribute(IntPtr h, int attr, ref int v, int size);
        [DllImport("dwmapi.dll")] static extern int DwmExtendFrameIntoClientArea(IntPtr h, ref Margins m);
        [StructLayout(LayoutKind.Sequential)] struct Margins { public int L, R, T, B; }

        /// Dark title, Mica backdrop (Windows 11), rounded corners. Returns true if Mica is active.
        public static bool ApplyBackdrop(Window w)
        {
            var h = new WindowInteropHelper(w).Handle;
            int dark = 1; DwmSetWindowAttribute(h, 20, ref dark, 4);           // DWMWA_USE_IMMERSIVE_DARK_MODE
            int round = 2; DwmSetWindowAttribute(h, 33, ref round, 4);         // DWMWA_WINDOW_CORNER_PREFERENCE = round
            if (Environment.OSVersion.Version.Build < 22621) return false;
            var m = new Margins { L = -1, R = -1, T = -1, B = -1 }; DwmExtendFrameIntoClientArea(h, ref m);
            int mica = 2; return DwmSetWindowAttribute(h, 38, ref mica, 4) == 0; // DWMWA_SYSTEMBACKDROP_TYPE = main window (Mica)
        }
    }
}
