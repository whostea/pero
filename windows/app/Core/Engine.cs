using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Windows;

namespace Pero.Core
{
    public sealed class EngineStatus
    {
        public bool EngineUp;
        public bool Connected;
        public int Path;          // 1 USB, 2 Wi-Fi UDP, 3 Wi-Fi TCP
        public double Rtt;
        public bool Eraser;
        public bool UsbService;
        public int UsbDevices;
        public int UsbCable;        // Apple devices Windows sees on USB, even without Apple's service
        public int BlenderClients;
        public string Video = "";   // "WxH" while the screen is streamed to the iPad
        public double VideoFps, VideoMbps;
        public string Ip = "";
        public string Peer = "";
        public EngineStatus Copy() => (EngineStatus)MemberwiseClone();
        public string PathName => Path switch { 1 => "USB", 2 => "Wi-Fi", 3 => "Wi-Fi (TCP)", _ => "—" };
    }

    public struct PenState
    {
        public int X, Y;               // screen px
        public double Raw, Out, Z;     // raw pencil pressure, pressure after the curve, hover distance 0..1
        public bool Contact, InRange, Eraser;
        public int TiltX, TiltY;
        public bool TiltEstimated, Hand; // iPadOS is guessing the tilt; a finger or palm is on the glass
        public double Nx, Ny;          // normalized position on the tablet
        public long Stamp;
    }

    /// <summary>
    /// Owns the native engine (pero-host.exe --engine) and the line connection to its local hub (127.0.0.1:47830).
    /// Events are raised on the UI thread.
    /// </summary>
    public sealed class Engine : IDisposable
    {
        public const int HubPort = 47830;
        public EngineStatus Status { get; private set; } = new();
        public List<(string Ip, string Name)> Devices { get; private set; } = new();
        public event Action? StatusChanged;
        public event Action<string>? Log;
        public event Action<string, bool>? Trigger;

        PenState pen; readonly object penLock = new();
        public PenState Pen { get { lock (penLock) return pen; } }

        Process? proc;
        TcpClient? client;
        readonly Thread thread;
        volatile bool quitting;
        readonly object sendLock = new();

        public Engine()
        {
            thread = new Thread(Run) { IsBackground = true, Name = "pero-hub" };
        }

        public static string EnginePath => System.IO.Path.Combine(AppContext.BaseDirectory, "pero-host.exe");

        public void Start()
        {
            StopForeignEngines();
            Launch();
            thread.Start();
        }

        /// A standalone pero-host (or an engine left behind) holds the hub port and the pen device: ask it to quit.
        static void StopForeignEngines()
        {
            try
            {
                using var c = new TcpClient();
                if (c.ConnectAsync("127.0.0.1", HubPort).Wait(300))
                {
                    var b = Encoding.ASCII.GetBytes("quit\n"); c.GetStream().Write(b, 0, b.Length);
                    Thread.Sleep(600);
                }
            }
            catch { }
            foreach (var p in Process.GetProcessesByName("pero-host"))
            {
                try { if (!p.WaitForExit(1500)) p.Kill(); } catch { }
            }
        }

        void Launch()
        {
            if (quitting || !File.Exists(EnginePath)) { if (!File.Exists(EnginePath)) RaiseLog($"engine not found: {EnginePath}"); return; }
            Directory.CreateDirectory(Settings.Dir);
            var psi = new ProcessStartInfo(EnginePath, $"--engine --config=\"{Settings.Dir}\" --parent={Environment.ProcessId}")
            { UseShellExecute = false, CreateNoWindow = true, WorkingDirectory = AppContext.BaseDirectory };
            try
            {
                proc = Process.Start(psi);
                if (proc != null)
                {
                    proc.EnableRaisingEvents = true;
                    proc.Exited += (_, _) =>
                    {
                        if (quitting) return;
                        RaiseLog("engine exited, restarting");
                        Thread.Sleep(800); Launch();
                    };
                }
            }
            catch (Exception e) { RaiseLog("engine start failed: " + e.Message); }
        }

        public void Send(string line)
        {
            lock (sendLock)
            {
                try { var b = Encoding.UTF8.GetBytes(line + "\n"); client?.GetStream().Write(b, 0, b.Length); } catch { }
            }
        }
        public void Reload() => Send("reload");

        void Run()
        {
            while (!quitting)
            {
                try
                {
                    var c = new TcpClient { NoDelay = true };
                    if (!c.ConnectAsync("127.0.0.1", HubPort).Wait(500)) { c.Dispose(); SetUp(false); Thread.Sleep(400); continue; }
                    lock (sendLock) client = c;
                    SetUp(true);
                    var s = c.GetStream();
                    var buf = new byte[65536]; var acc = new StringBuilder();
                    while (!quitting)
                    {
                        int n = s.Read(buf, 0, buf.Length);
                        if (n <= 0) break;
                        acc.Append(Encoding.UTF8.GetString(buf, 0, n));
                        int nl;
                        while ((nl = IndexOf(acc, '\n')) >= 0)
                        {
                            var line = acc.ToString(0, nl); acc.Remove(0, nl + 1);
                            Handle(line);
                        }
                    }
                }
                catch { }
                lock (sendLock) { client?.Dispose(); client = null; }
                SetUp(false);
                Thread.Sleep(300);
            }
        }

        static int IndexOf(StringBuilder sb, char ch) { for (int i = 0; i < sb.Length; i++) if (sb[i] == ch) return i; return -1; }

        void SetUp(bool up)
        {
            if (Status.EngineUp == up) return;
            var st = Status.Copy(); st.EngineUp = up; if (!up) st.Connected = false;
            Status = st; Ui(() => StatusChanged?.Invoke());
        }

        void Handle(string line)
        {
            int sp = line.IndexOf(' ');
            string kind = sp < 0 ? line : line[..sp], rest = sp < 0 ? "" : line[(sp + 1)..];
            switch (kind)
            {
                case "pen":
                {
                    var p = rest.Split(' ');
                    if (p.Length < 12) return;
                    var ci = CultureInfo.InvariantCulture;
                    var st = new PenState
                    {
                        X = int.Parse(p[0], ci), Y = int.Parse(p[1], ci),
                        Raw = double.Parse(p[2], ci), Out = double.Parse(p[3], ci), Z = double.Parse(p[4], ci),
                        Contact = p[5] == "1", InRange = p[6] == "1", Eraser = p[7] == "1",
                        TiltX = int.Parse(p[8], ci), TiltY = int.Parse(p[9], ci),
                        Nx = double.Parse(p[10], ci), Ny = double.Parse(p[11], ci), Stamp = Environment.TickCount64,
                    };
                    if (p.Length > 12 && int.TryParse(p[12], out int fl)) { st.TiltEstimated = (fl & 1) != 0; st.Hand = (fl & 2) != 0; }
                    lock (penLock) pen = st;
                    break;
                }
                case "status":
                {
                    var st = new EngineStatus { EngineUp = true };
                    int pi = rest.IndexOf("peer=", StringComparison.Ordinal);
                    if (pi >= 0) { st.Peer = rest[(pi + 5)..]; rest = rest[..pi]; }
                    foreach (var kv in rest.Split(' ', StringSplitOptions.RemoveEmptyEntries))
                    {
                        int eq = kv.IndexOf('='); if (eq < 0) continue;
                        string k = kv[..eq], val = kv[(eq + 1)..];
                        switch (k)
                        {
                            case "connected": st.Connected = val == "1"; break;
                            case "path": st.Path = int.Parse(val); break;
                            case "rtt": st.Rtt = double.Parse(val, CultureInfo.InvariantCulture); break;
                            case "eraser": st.Eraser = val == "1"; break;
                            case "usbsvc": st.UsbService = val == "1"; break;
                            case "usbdev": st.UsbDevices = int.Parse(val); break;
                            case "usbcable": st.UsbCable = int.Parse(val); break;
                            case "video": st.Video = val; break;
                            case "vfps": st.VideoFps = double.Parse(val, CultureInfo.InvariantCulture); break;
                            case "vmbps": st.VideoMbps = double.Parse(val, CultureInfo.InvariantCulture); break;
                            case "blender": st.BlenderClients = int.Parse(val); break;
                            case "ip": st.Ip = val == "-" ? "" : val; break;
                        }
                    }
                    Status = st; Ui(() => StatusChanged?.Invoke());
                    break;
                }
                case "devices":
                {
                    var list = new List<(string, string)>();
                    foreach (var d in rest.Split(' ', StringSplitOptions.RemoveEmptyEntries))
                    {
                        int bar = d.IndexOf('|'); if (bar > 0) list.Add((d[..bar], d[(bar + 1)..]));
                    }
                    // names may contain spaces: re-split on " <ip>|" boundaries
                    if (rest.Contains('|'))
                    {
                        list.Clear();
                        var parts = System.Text.RegularExpressions.Regex.Split(" " + rest, @" (?=\d+\.\d+\.\d+\.\d+\|)");
                        foreach (var part in parts) { var t = part.Trim(); int bar = t.IndexOf('|'); if (bar > 0) list.Add((t[..bar], t[(bar + 1)..])); }
                    }
                    Devices = list;
                    break;
                }
                case "trigger":
                {
                    var p = rest.Split(' ');
                    if (p.Length == 2) Ui(() => Trigger?.Invoke(p[0], p[1] == "down"));
                    break;
                }
                case "log": RaiseLog(rest); break;
            }
        }

        void RaiseLog(string s) => Ui(() => Log?.Invoke(s));
        static void Ui(Action a) { var d = Application.Current?.Dispatcher; if (d != null) d.BeginInvoke(a); }

        public void Dispose()
        {
            quitting = true;
            Send("quit");
            try { if (proc != null && !proc.WaitForExit(1500)) proc.Kill(); } catch { }
            lock (sendLock) client?.Dispose();
        }
    }
}
