// Pero engine: turns an iPad + Apple Pencil into a Windows pen tablet.
//
// The iPad app is the server; this engine connects to it over USB (Apple usbmux) or Wi-Fi (Bonjour/TCP + UDP)
// and replays Pencil samples as a synthetic Windows Ink pen (pressure, tilt, hover, eraser). Finger input can be
// turned into gestures, a Windows touchscreen or a trackpad. A localhost "hub" (127.0.0.1:47830, text lines)
// streams live state to the Pero settings app and to Blender Link, and accepts commands from them.
//
//   pero-host.exe                       standalone, with its own small tray icon
//   pero-host.exe --engine --config=DIR --parent=PID   headless engine driven by Pero.exe (the C# app)
//   extra: --dry (log instead of injecting), --nogui, --exit-after=SECONDS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <timeapi.h>
#include <setupapi.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <share.h>
#include <cmath>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <map>
#include <set>
#include <algorithm>
#include "stream.h"
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dnsapi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "setupapi.lib")

// ================================================================ protocol (see PROTOCOL.md)
enum : uint8_t {
    MSG_HELLO = 1, MSG_HELLO_ACK, MSG_PEN, MSG_PING, MSG_PONG, MSG_ACTION, MSG_STATUS, MSG_CONFIG, MSG_BYE,
    MSG_SETTINGS = 10, MSG_TRIGGER = 11, MSG_GESTURE = 12, MSG_TOUCH = 13
};
enum : uint8_t { F_CONTACT = 1, F_RANGE = 2, F_ERASER = 4, F_BARREL = 8, F_TILT = 16, F_ROLL = 32,
                 F_TILT_EST = 64,   // iPadOS guessed the tilt and will not correct it (screen edge, signal blocked)
                 F_FINGER = 128 };  // a finger or palm is on the glass

static const uint32_t kMagic = 0x4F524550; // "PERO"
static const uint16_t kVersion = 1;
static const uint16_t kTcpPort = 47810;
static const uint16_t kHubPort = 47830;

struct PenSample {
    uint32_t seq, t;
    float x, y, pressure, alt, az, z, roll;
    uint8_t flags;
};

struct Writer {
    std::vector<uint8_t> b;
    template <class T> void put(T v) { const uint8_t* p = (const uint8_t*)&v; b.insert(b.end(), p, p + sizeof(T)); }
    void str(const std::string& s) { uint8_t n = (uint8_t)std::min<size_t>(s.size(), 255); put(n); b.insert(b.end(), s.begin(), s.begin() + n); }
};
struct Reader {
    const uint8_t* p; size_t n, i = 0; bool ok = true;
    Reader(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
    template <class T> T get() { T v{}; if (i + sizeof(T) > n) { ok = false; return v; } memcpy(&v, p + i, sizeof(T)); i += sizeof(T); return v; }
    std::string str() { uint8_t len = get<uint8_t>(); if (i + len > n) { ok = false; return {}; } std::string s((const char*)p + i, len); i += len; return s; }
    size_t left() const { return n - i; }
};
static std::vector<uint8_t> frame(uint8_t type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> f; uint16_t len = (uint16_t)(payload.size() + 1);
    f.push_back(len & 0xFF); f.push_back(len >> 8); f.push_back(type);
    f.insert(f.end(), payload.begin(), payload.end());
    return f;
}

// ================================================================ util
static LARGE_INTEGER g_qpf;
static uint64_t nowUs() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return (uint64_t)(c.QuadPart * 1000000.0 / g_qpf.QuadPart); }
static std::wstring g_exeDir, g_cfgDir;
static FILE* g_log = nullptr;
static std::mutex g_logMx;
static void hubBroadcast(const std::string& line); // defined with the hub
static void logf(const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    { std::lock_guard<std::mutex> l(g_logMx);
      if (g_log) { fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf); fflush(g_log); } }
    OutputDebugStringA(buf); OutputDebugStringA("\n");
    hubBroadcast(std::string("log ") + buf);
}
static std::wstring widen(const std::string& s) { int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0); std::wstring w(n ? n - 1 : 0, 0); if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n); return w; }
static std::string narrow(const std::wstring& w) { int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr); std::string s(n ? n - 1 : 0, 0); if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr); return s; }
static std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static float clampf(float v, float a, float b) { return std::min(b, std::max(a, v)); }

// ================================================================ config
// One INI file, [pero] section, shared with the settings app. Every key is optional.
struct ExpressKey { std::string label, action; };
struct Config {
    int monitor = 0;            // index (primary first); -1 = all monitors; -2 = custom region
    RECT region{ 0, 0, 1920, 1080 };
    int hoverMode = 0;          // 0 ghost overlay (mouse untouched), 1 real pen hover, 2 no hover
    bool restoreCursor = false;
    float c1x = 0.25f, c1y = 0.25f, c2x = 0.75f, c2y = 0.75f; // pressure curve: cubic bezier (0,0)-(c1)-(c2)-(1,1)
    float pMin = 0, pMax = 1, pThreshold = 0, pSmooth = 0, posSmooth = 0;
    float hoverSmooth = 0.5f;   // 0 off .. 1 very steady; hover only, never strokes
    float tiltSteady = 0.35f;   // 0 off .. 1; tilt while drawing: glitch guard + light smoothing
    bool tilt = true;
    float ghostSize = 1, ghostOpacity = 1; uint32_t ghostColor = 0xFFFFFF, ghostColor2 = 0xA07BFF, eraserColor = 0xFF7366;
    int ghostStyle = 2; bool ghostTilt = true, ghostAnim = true, ghostContact = false, ghostGlide = true;
    std::string host, lastHost;
    bool useUsb = true, useWifi = true;
    int fingerMode = 1;         // 0 off, 1 gestures, 2 Windows touchscreen, 3 trackpad
    float trackpadSpeed = 1.6f;
    int pinchMode = 1;          // 0 off, 1 ctrl+wheel, 2 wheel (Blender), 3 ctrl +/-
    int panMode = 1;            // 0 off, 1 scroll, 2 middle drag (Blender orbit), 3 shift+middle drag (Blender pan), 4 space+drag
    std::map<std::string, std::string> actions; // trigger -> action
    std::vector<ExpressKey> express; int expressSide = 0; bool expressOn = true;
    bool ipadTrail = true, ipadAspect = true, ipadGhost = true;
    bool stream = false, streamUsbOnly = false; int streamFps = 60, streamKbps = 30000; // screen on the iPad
    bool blenderLink = true;
};
static Config g_cfg;
static std::mutex g_cfgMx;
static std::wstring iniPath() { return g_cfgDir + L"\\pero.ini"; }
static Config cfg() { std::lock_guard<std::mutex> l(g_cfgMx); return g_cfg; }

static std::map<std::string, std::string> readIni() {
    std::map<std::string, std::string> m;
    std::vector<wchar_t> buf(1 << 16);
    DWORD n = GetPrivateProfileSectionW(L"pero", buf.data(), (DWORD)buf.size(), iniPath().c_str());
    for (DWORD i = 0; i < n;) {
        std::wstring line(&buf[i]); i += (DWORD)line.size() + 1;
        size_t eq = line.find(L'='); if (eq == std::wstring::npos) continue;
        m[narrow(line.substr(0, eq))] = narrow(line.substr(eq + 1));
    }
    return m;
}
static void loadConfig() {
    auto m = readIni();
    auto s = [&](const char* k, const std::string& d) { auto it = m.find(k); return it == m.end() ? d : it->second; };
    auto i = [&](const char* k, int d) { auto it = m.find(k); return it == m.end() || it->second.empty() ? d : atoi(it->second.c_str()); };
    auto f = [&](const char* k, float d) { auto it = m.find(k); return it == m.end() || it->second.empty() ? d : (float)atof(it->second.c_str()); };
    auto b = [&](const char* k, bool d) { return i(k, d ? 1 : 0) != 0; };
    auto hex = [&](const char* k, uint32_t d) { auto it = m.find(k); return it == m.end() ? d : (uint32_t)strtoul(it->second.c_str() + (it->second[0] == '#'), nullptr, 16); };
    Config c;
    c.monitor = i("monitor", 0);
    c.region = { i("regionX", 0), i("regionY", 0), i("regionX", 0) + std::max(16, i("regionW", 1920)), i("regionY", 0) + std::max(16, i("regionH", 1080)) };
    c.hoverMode = i("hoverMode", 0); c.restoreCursor = b("restoreCursor", false);
    c.c1x = clampf(f("curveX1", .25f), 0, 1); c.c1y = clampf(f("curveY1", .25f), 0, 1);
    c.c2x = clampf(f("curveX2", .75f), 0, 1); c.c2y = clampf(f("curveY2", .75f), 0, 1);
    c.pMin = clampf(f("pressureMin", 0), 0, 1); c.pMax = clampf(f("pressureMax", 1), 0, 1);
    c.pThreshold = clampf(f("pressureThreshold", 0), 0, 0.9f);
    c.hoverSmooth = clampf(f("hoverSmoothing", 0.5f), 0, 1);
    c.pSmooth = clampf(f("pressureSmoothing", 0), 0, 0.95f); c.posSmooth = clampf(f("positionSmoothing", 0), 0, 0.95f);
    c.tilt = b("tilt", true); c.tiltSteady = clampf(f("tiltSmoothing", 0.35f), 0, 1);
    c.ghostSize = clampf(f("ghostSize", 1), 0.3f, 4); c.ghostOpacity = clampf(f("ghostOpacity", 1), 0.1f, 1);
    c.ghostColor = hex("ghostColor", 0xFFFFFF); c.ghostColor2 = hex("ghostColor2", 0xA07BFF); c.eraserColor = hex("eraserColor", 0xFF7366);
    c.ghostStyle = std::clamp(i("ghostStyle", 2), 0, 2); c.ghostTilt = b("ghostTilt", true); c.ghostAnim = b("ghostAnim", true); c.ghostContact = b("ghostContact", false); c.ghostGlide = b("ghostGlide", true);
    c.host = s("host", ""); c.lastHost = s("lastHost", "");
    c.useUsb = b("useUsb", true); c.useWifi = b("useWifi", true);
    c.fingerMode = i("fingerMode", 1); c.trackpadSpeed = clampf(f("trackpadSpeed", 1.6f), 0.1f, 10);
    c.pinchMode = i("pinchMode", 1); c.panMode = i("panMode", 1);
    const char* trig[][2] = {
        { "pencil.doubleTap", "eraser" }, { "pencil.squeeze", "barrel" },
        { "gesture.tap2", "keys:ctrl+z" }, { "gesture.tap3", "keys:ctrl+shift+z" }, { "gesture.tap4", "none" },
        { "gesture.longPress", "mouse:right" },
    };
    for (auto& t : trig) c.actions[t[0]] = s((std::string("action.") + t[0]).c_str(), t[1]);
    int n = i("express.count", -1);
    if (n < 0) { // defaults that make sense in most paint apps
        const char* def[][2] = { { "Undo", "keys:ctrl+z" }, { "Redo", "keys:ctrl+shift+z" }, { "Brush", "keys:b" }, { "Eraser", "keys:e" },
                                 { "Pan", "keys:space" }, { "Ctrl", "keys:ctrl" }, { "Shift", "keys:shift" }, { "Alt", "keys:alt" },
                                 { "Size -", "keys:[" }, { "Size +", "keys:]" } };
        for (auto& d : def) c.express.push_back({ d[0], d[1] });
    } else {
        for (int k = 0; k < n && k < 32; k++) {
            std::string p = "express." + std::to_string(k) + ".";
            c.express.push_back({ s((p + "label").c_str(), "Key"), s((p + "action").c_str(), "none") });
        }
    }
    c.expressSide = i("expressSide", 0); c.expressOn = b("expressKeys", true);
    c.ipadTrail = b("ipadTrail", true); c.ipadAspect = b("ipadAspect", true); c.ipadGhost = b("ipadGhost", true);
    c.stream = b("stream", false); c.streamUsbOnly = b("streamUsbOnly", false);
    c.streamFps = std::clamp(i("streamFps", 60), 10, 120); c.streamKbps = std::clamp(i("streamKbps", 30000), 2000, 150000);
    c.blenderLink = b("blenderLink", true);
    std::lock_guard<std::mutex> l(g_cfgMx); g_cfg = c;
}
static void iniSet(const char* k, const std::string& v) { WritePrivateProfileStringW(L"pero", widen(k).c_str(), widen(v).c_str(), iniPath().c_str()); }

// pressure curve lookup table, rebuilt on reload
static float g_curveLut[1025];
static void buildCurve() {
    Config c = cfg();
    const int N = 4096; std::vector<float> xs(N + 1), ys(N + 1);
    for (int k = 0; k <= N; k++) {
        float t = k / (float)N, u = 1 - t;
        xs[k] = 3 * u * u * t * c.c1x + 3 * u * t * t * c.c2x + t * t * t;
        ys[k] = 3 * u * u * t * c.c1y + 3 * u * t * t * c.c2y + t * t * t;
    }
    for (int k = 0, j = 0; k <= 1024; k++) {
        float x = k / 1024.f;
        while (j < N && xs[j + 1] < x) j++;
        float x0 = xs[j], x1 = xs[std::min(j + 1, N)], y0 = ys[j], y1 = ys[std::min(j + 1, N)];
        g_curveLut[k] = clampf(x1 > x0 ? y0 + (y1 - y0) * (x - x0) / (x1 - x0) : y0, 0, 1);
    }
}
static float mapPressure(float raw) {
    Config c = cfg();
    raw = clampf(raw, 0, 1);
    if (raw <= c.pThreshold) raw = 0; else raw = (raw - c.pThreshold) / (1 - c.pThreshold);
    float fi = raw * 1024; int i0 = (int)fi; int i1 = std::min(1024, i0 + 1);
    float y = g_curveLut[i0] + (g_curveLut[i1] - g_curveLut[i0]) * (fi - i0);
    return c.pMin + (c.pMax - c.pMin) * y;
}

// ================================================================ monitors
struct Mon { RECT r; std::wstring name; bool primary; };
static std::vector<Mon> enumMonitors() {
    std::vector<Mon> v;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM lp) -> BOOL {
        MONITORINFOEXW mi{}; mi.cbSize = sizeof mi; GetMonitorInfoW(h, &mi);
        ((std::vector<Mon>*)lp)->push_back({ mi.rcMonitor, mi.szDevice, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 });
        return TRUE; }, (LPARAM)&v);
    std::stable_sort(v.begin(), v.end(), [](const Mon& a, const Mon& b) { return a.primary > b.primary; });
    return v;
}
static std::mutex g_rectMx;
static RECT g_target{};
static std::atomic<bool> g_targetChanged{ false };
static void updateTarget() {
    auto mons = enumMonitors(); Config c = cfg(); RECT r;
    if (c.monitor == -2) r = c.region;
    else if (c.monitor == -1) {
        r.left = GetSystemMetrics(SM_XVIRTUALSCREEN); r.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        r.right = r.left + GetSystemMetrics(SM_CXVIRTUALSCREEN); r.bottom = r.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    } else r = (c.monitor >= 0 && c.monitor < (int)mons.size()) ? mons[c.monitor].r : (mons.empty() ? RECT{ 0, 0, 1920, 1080 } : mons[0].r);
    { std::lock_guard<std::mutex> l(g_rectMx); g_target = r; }
    g_targetChanged = true;
    logf("target rect %ld,%ld %ldx%ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
}
static RECT target() { std::lock_guard<std::mutex> l(g_rectMx); return g_target; }
static POINT mapPoint(float x, float y) {
    RECT r = target();
    x = clampf(x, 0, 1); y = clampf(y, 0, 1);
    return { r.left + (LONG)lroundf(x * (r.right - r.left - 1)), r.top + (LONG)lroundf(y * (r.bottom - r.top - 1)) };
}
// Synthetic pointer coordinates are relative to the virtual desktop's top-left, not the primary monitor
// (verified: with a monitor at x=-3840, injecting x=1000 lands at -2840).
static POINT toInjectSpace(POINT p) { return { p.x - GetSystemMetrics(SM_XVIRTUALSCREEN), p.y - GetSystemMetrics(SM_YVIRTUALSCREEN) }; }

// ================================================================ ghost overlay (UI thread owns the window)
static HWND g_ghostWnd = nullptr, g_trayWnd = nullptr, g_msgWnd = nullptr;
struct GhostState {
    float x, y; float z, alt, az; bool visible, eraser, tilt;
    // motion between samples: the iPad reports hover at its display rate (120 Hz at best), the ghost is
    // drawn at the monitor's rate (often 144-240 Hz), so frames in between glide along the Pencil's velocity
    float vx = 0, vy = 0;            // px/s
    uint64_t tUs = 0;                // when this sample arrived
    float interval = 1.f / 120;      // running average gap between samples
    bool pinned = false;             // contact: stay exactly on the sample
};
static HANDLE g_ghostTimer = nullptr;            // high-resolution tick, one per monitor refresh while the ghost shows
static std::atomic<uint32_t> g_ghostSamples{ 0 };
static std::mutex g_ghostMx;
static GhostState g_ghost{};
static std::atomic<bool> g_ghostPending{ false }, g_ghostStyleDirty{ true };
static const UINT WM_GHOST = WM_APP + 1, WM_TRAY = WM_APP + 2, WM_STATUSCHG = WM_APP + 3, WM_RELOAD = WM_APP + 4;
static bool g_dry = false, g_nogui = false, g_engine = false;

static void postGhost(float x, float y, float z, bool visible, bool eraser, float alt = 1.5708f, float az = 0, bool tilt = false, bool pinned = false) {
    if (g_nogui || !g_ghostWnd) return;
    bool changed;
    {
        std::lock_guard<std::mutex> l(g_ghostMx);
        GhostState n{ x, y, z, alt, az, visible, eraser, tilt };
        n.tUs = nowUs(); n.pinned = pinned; n.interval = g_ghost.interval;
        if (visible && g_ghost.visible && !pinned && !g_ghost.pinned) {
            float dt = (float)(n.tUs - g_ghost.tUs) * 1e-6f;
            if (dt < 0.0015f) { n.vx = g_ghost.vx; n.vy = g_ghost.vy; }           // two samples in one packet
            else if (dt < 0.1f) {
                n.vx = g_ghost.vx + 0.6f * ((x - g_ghost.x) / dt - g_ghost.vx);
                n.vy = g_ghost.vy + 0.6f * ((y - g_ghost.y) / dt - g_ghost.vy);
                n.interval = g_ghost.interval + 0.15f * (dt - g_ghost.interval);
            }
        }
        changed = visible != g_ghost.visible;
        g_ghost = n;
    }
    if (visible) g_ghostSamples++;
    // drawing is driven by the refresh-rate tick; a message is only needed to start or stop it
    if (changed && !g_ghostPending.exchange(true)) PostMessageW(g_ghostWnd, WM_GHOST, 0, 0);
}

// ---------------------------------------------------------------- ghost "shader"
// The ghost is drawn per pixel on the CPU into a premultiplied BGRA bitmap and shown with
// UpdateLayeredWindow (click-through, never touches the cursor). Layers, bottom to top:
// soft dark shadow (readable on white), neon glow, range track, distance ring (shrinks as the
// Pencil approaches, lit on the side the Pencil leans to), tilt beam = the Pencil's shadow
// (length = how far it leans), chevrons flowing along the beam toward the tip, cap marker, centre dot.
struct GhostLook {
    int style = 2;             // 0 classic ring, 1 rich (glow + tilt), 2 natural (iPadOS-like, default)
    float scale = 1;           // dpi/96 * ghostSize
    float z = 1;               // hover distance 0 (touching) .. 1 (far)
    bool tilt = false; float alt = 1.5708f, az = 0;
    bool eraser = false, anim = true, showTilt = true;
    uint32_t colA = 0xFFFFFF, colB = 0xA07BFF, eraserCol = 0xFF7366;
    float opacity = 1, time = 0;
    float ox = 0, oy = 0;      // subpixel offset of the hotspot, so slow motion glides instead of stepping
};
struct GRgb { float r, g, b; };
static inline GRgb gRgb(uint32_t c) { return { ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f }; }
static inline GRgb gMix(GRgb a, GRgb b, float t) { return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }
static inline float gSat(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static inline float gSmooth(float e0, float e1, float x) { float t = gSat((x - e0) / (e1 - e0)); return t * t * (3 - 2 * t); }
static inline float gSeg(float px, float py, float ax, float ay, float bx, float by, float* tOut = nullptr) {
    float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? gSat(((px - ax) * dx + (py - ay) * dy) / l2) : 0;
    if (tOut) *tOut = t;
    float ex = px - ax - dx * t, ey = py - ay - dy * t; return sqrtf(ex * ex + ey * ey);
}
// Two circles (r1 at the origin, r2 at distance h along +u) joined by their tangents: disc -> rounded arrow.
static inline float gUnevenCapsule(float u, float v, float r1, float r2, float h) {
    v = fabsf(v);
    if (h < 1e-3f) return sqrtf(u * u + v * v) - std::max(r1, r2);
    float b = (r1 - r2) / h, a = sqrtf(std::max(0.f, 1 - b * b));
    float k = a * u - b * v;
    if (k < 0) return sqrtf(u * u + v * v) - r1;
    if (k > a * h) return sqrtf((u - h) * (u - h) + v * v) - r2;
    return a * v + b * u - r1;
}
struct GPx { float r = 0, g = 0, b = 0, a = 0; inline void over(GRgb c, float al) { if (al <= 0) return; if (al > 1) al = 1; float k = 1 - al; r = c.r * al + r * k; g = c.g * al + g * k; b = c.b * al + b * k; a = al + a * k; } };

static int ghostCanvasSize(const GhostLook& L) {
    float half = L.style == 0 ? 24 * L.scale : L.style == 2 ? (36 + 12) * L.scale + 4 : (20 + 3.5f + 50 + 6 + 18) * L.scale;
    return ((int)ceilf(half) * 2) | 1;
}

static void ghostShadeRows(uint32_t* px, int size, const GhostLook& L, int j0, int j1) {
    const float s = L.scale, c = size * 0.5f, cx = c + L.ox, cy = c + L.oy;
    const float zc = gSat(L.z), near_ = 1 - zc;
    GRgb A = gRgb(L.eraser ? L.eraserCol : L.colA), B = gRgb(L.eraser ? L.eraserCol : L.colB);
    if (L.eraser) B = gMix(B, { 1, 1, 1 }, 0.35f);
    const GRgb white{ 1, 1, 1 }, black{ 0, 0, 0 };

    if (L.style == 0) { // classic: dark halo + tinted ring + centre dot
        float R = (4.f + 14.f * zc) * s;
        for (int j = 0; j < size; j++) for (int i = 0; i < size; i++) {
            float x = i + 0.5f - cx, y = j + 0.5f - cy, d = sqrtf(x * x + y * y);
            GPx o;
            o.over(black, std::max(0.f, 1.f - fabsf(d - R) / (2.2f * std::max(1.f, s * 0.7f))) * 0.55f);
            o.over(A, gSat(1.f - fabsf(d - R) / (0.9f * std::max(1.f, s * 0.6f))));
            o.over(white, gSat(1.f - d / (1.3f * std::max(1.f, s * 0.6f))) * 0.9f);
            float op = L.opacity;
            px[j * size + i] = ((uint32_t)(o.a * op * 255) << 24) | ((uint32_t)(o.r * op * 255) << 16) | ((uint32_t)(o.g * op * 255) << 8) | (uint32_t)(o.b * op * 255);
        }
        return;
    }

    if (L.style == 2) { // natural (default): one glass shape that morphs with the Pencil
        // Upright Pencil = a disc, like the iPadOS pointer. As it leans, the disc stretches into a rounded
        // arrow: a fine point exactly at the hotspot, the body trailing off towards the Pencil's cap like
        // its shadow. Translucent fill, hairline rim, a light edge on top, soft drop shadow.
        const float Rd = (5.5f + 3.5f * zc) * s;                 // disc shrinks a little as the Pencil comes closer
        const float fadeIn = 0.5f + 0.5f * near_;                // and gets more solid
        const float dirx = cosf(L.az), diry = sinf(L.az);
        float lean = L.tilt && L.showTilt ? gSat(cosf(L.alt) / cosf(0.30f)) : 0;
        const float e = gSat((lean - 0.04f) / 0.96f);
        const float r1 = Rd + (1.35f * s - Rd) * gSmooth(0, 0.55f, e); // the tip sharpens quickly
        const float r2 = Rd * (1 - 0.10f * e);                   // the tail stays round
        const float h = std::max(24 * s * e, (r2 - r1) * 1.05f); // length = how far the Pencil leans
        GRgb tint = gMix(white, gRgb(L.colA), 0.45f);
        GRgb erz = gMix(white, gRgb(L.eraserCol), 0.6f);
        const float sigS = 2.4f * s * (1 + 0.8f * zc), rw = std::max(1.3f, 0.95f * s);
        const float dotA = 1 - gSmooth(0.04f, 0.22f, e);           // the centre dot hands over to the arrow's point
        const float rdot = std::max(1.1f, 0.75f * s);
        const float lx = -0.45f, ly = -0.89f;                    // light from the upper left, as in iPadOS
        const float maxR = h + r2 + 4 * sigS;
        for (int j = j0; j < j1; j++) {
            uint32_t* row = px + j * size;
            float y = j + 0.5f - cy;
            for (int i = 0; i < size; i++) {
                float x = i + 0.5f - cx, d0 = sqrtf(x * x + y * y);
                if (d0 > maxR) { row[i] = 0; continue; }
                float u = x * dirx + y * diry, v = -x * diry + y * dirx;
                float d = gUnevenCapsule(u, v, r1, r2, h);
                GPx o;
                // 1 soft drop shadow, slightly below the shape
                float ys = y - 0.9f * s, us = x * dirx + ys * diry, vs = -x * diry + ys * dirx;
                float dsh = gUnevenCapsule(us, vs, r1, r2, h);
                if (L.eraser) dsh = fabsf(dsh + rw * 0.5f) - rw * 0.5f;   // a ring casts a ring
                dsh = std::max(0.f, dsh);
                o.over(black, 0.20f * expf(-dsh * dsh / (sigS * sigS)) * fadeIn);
                if (!L.eraser) {
                    float cov = gSat(0.5f - d);
                    float t = gSat(u / (h + r2));                         // 0 at the point .. 1 at the tail
                    // 2 glass fill: denser at the point, fading out along the tail like a shadow
                    o.over(gMix(tint, white, 0.45f * t), (0.56f - 0.30f * t * e) * cov * fadeIn);
                    // 3 thickness: a faint brightening just inside the edge
                    o.over(white, 0.10f * gSmooth(-3.2f * s, 0, d) * cov * fadeIn);
                    // 4 hairline rim: dark outside so it reads on paper, light inside with a highlight on top
                    float uc = std::min(std::max(u, 0.f), h), nu = u - uc, nl = std::max(1e-3f, sqrtf(nu * nu + v * v));
                    float nx = (nu * dirx - v * diry) / nl, ny = (nu * diry + v * dirx) / nl;
                    float spec = 0.35f + 0.65f * gSat(0.5f + 0.5f * (nx * lx + ny * ly));
                    o.over(black, 0.30f * gSat(1 - fabsf(d - 0.5f)) * fadeIn);
                    o.over(white, 0.80f * spec * gSat(1 - fabsf(d + 0.7f)) * fadeIn);
                } else {
                    // eraser: the same shape, hollow, the way iPadOS previews an eraser
                    o.over(black, 0.32f * gSat(1 - fabsf(d - 0.6f)) * fadeIn);
                    o.over(erz, 0.95f * gSat(0.5f - d) * gSat(0.5f + d + rw) * fadeIn);
                    o.over(black, 0.32f * gSat(1 - fabsf(d + rw + 0.6f)) * fadeIn);
                }
                // 5 hotspot dot while the shape is still round
                if (dotA > 0) {
                    o.over(white, 0.9f * gSat(rdot + 1.5f - d0) * dotA * fadeIn);
                    o.over(GRgb{ 0.11f, 0.11f, 0.12f }, gSat(rdot - d0 + 0.5f) * dotA);
                }
                float op = L.opacity;
                row[i] = ((uint32_t)(gSat(o.a * op) * 255) << 24) | ((uint32_t)(gSat(o.r * op) * 255) << 16) |
                         ((uint32_t)(gSat(o.g * op) * 255) << 8) | (uint32_t)(gSat(o.b * op) * 255);
            }
        }
        return;
    }

    // geometry
    const float Rmax = 20 * s, R = (5 + 15 * zc) * s;          // distance ring
    const float ringW = (1.1f + 0.5f * near_) * s;              // half-width of the ring stroke
    const float dirx = cosf(L.az), diry = sinf(L.az);           // towards the Pencil's cap (its shadow)
    float lean = L.tilt && L.showTilt ? gSat(cosf(L.alt) / cosf(0.30f)) : 0;
    const bool beam = lean > 0.06f;
    const float bStart = R + 3.5f * s, bLen = 50 * s * lean, bEnd = bStart + bLen;
    const float w0 = 2.4f * s, w1 = 0.8f * s;                  // beam half-width near / far
    const float sp = 11.f * s, chevH = 4.2f * s, chevW = 1.05f * s;
    const float phase = L.anim ? fmodf(L.time * 26.f * s, sp) : 0;
    const float glowK = (0.42f + 0.45f * near_) * (L.eraser ? 0.8f : 1.f);
    const float sigG = 5.5f * s, sigS = 2.6f * s, reach = 3 * sigG;
    const float spin = L.anim ? L.time * 1.1f : 0;
    const float capX = dirx * (bEnd + 2.5f * s), capY = diry * (bEnd + 2.5f * s);
    // reticle: four arrows just outside the ring pointing at the tip; they ride the ring in as the
    // Pencil comes closer, and sit diagonally to the lean so the beam passes between them
    const float retBase = beam ? L.az + 0.7854f : spin * 0.35f;
    float retC[4], retS[4];
    for (int k = 0; k < 4; k++) { retC[k] = cosf(retBase + k * 1.5708f); retS[k] = sinf(retBase + k * 1.5708f); }
    const float aTip = R + ringW + 1.6f * s, aBase = aTip + 4.6f * s, aHalf = 2.7f * s;
    const float ringZone = std::max(Rmax + 2 * s, aBase) + reach;
    const float tickStep = 6.2831853f / 24;

    for (int j = j0; j < j1; j++) {
        uint32_t* row = px + j * size;
        float y = j + 0.5f - cy;
        for (int i = 0; i < size; i++) {
            float x = i + 0.5f - cx;
            float d = sqrtf(x * x + y * y);
            // early out: only pixels near the ring or near the beam can be lit
            float tb = 0, beamRaw = beam ? gSeg(x, y, dirx * bStart, diry * bStart, capX, capY, &tb) : 1e9f;
            if (d > ringZone && beamRaw > reach + w0 + 3 * s) { row[i] = 0; continue; }
            float th = atan2f(y, x);

            // distances (pixels) to each shape's edge; negative = inside
            float dRing = fabsf(d - R) - ringW;
            float dDot = d - 1.7f * s;
            float u = x * dirx + y * diry, v = -x * diry + y * dirx;
            float dBeam = 1e9f;
            if (beam) { float raw = gSeg(x, y, dirx * bStart, diry * bStart, dirx * bEnd, diry * bEnd, &tb); dBeam = raw - (w0 + (w1 - w0) * tb); }
            float dCap = beam ? fabsf(sqrtf((x - capX) * (x - capX) + (y - capY) * (y - capY)) - 2.3f * s) - 0.75f * s : 1e9f;
            float dArr = 1e9f;
            for (int k = 0; k < 4; k++) {
                float rr = x * retC[k] + y * retS[k], tt = fabsf(-x * retS[k] + y * retC[k]);
                float hw = aHalf * gSat((rr - aTip) / (aBase - aTip));
                float e = std::max(std::max(aTip - rr, rr - aBase), (tt - hw) * 0.86f);
                dArr = std::min(dArr, e);
            }
            float dRingAll = std::min(dRing, dDot), dBeamAll = std::min(dBeam, dCap); // what glows
            float dAll = std::min(std::min(dRingAll, dBeamAll), dArr);                  // what casts a shadow

            float gt = 0.5f + 0.5f * sinf(th + spin);                  // slow rotating gradient
            GRgb ringCol = gMix(A, B, gt), beamCol = gMix(A, B, tb);
            float lit = beam ? 0.55f + 0.45f * (x * dirx + y * diry) / std::max(d, 1e-3f) : 1.f; // brighter towards the lean
            GPx o;

            // 1 soft shadow, so the ghost reads on white canvases too
            float ds = std::max(0.f, dAll);
            o.over(black, 0.4f * expf(-ds * ds / (sigS * sigS)));
            // 2 neon glow: each shape glows in its own colour, summed and faded out before the canvas edge
            float gR = expf(-std::max(0.f, dRingAll) / sigG) * lit, gB = beam ? expf(-std::max(0.f, dBeamAll) / sigG) * 0.9f : 0;
            float gSum = gR + gB;
            if (gSum > 1e-4f) {
                GRgb gc = gMix(ringCol, beamCol, gB / gSum);
                o.over(gc, glowK * std::min(1.f, gSum) * (1 - gSmooth(reach * 0.6f, reach, ds)));
            }
            // 3 range track: 24 ticks where the ring starts when the Pencil enters range
            {
                float a = roundf(th / tickStep) * tickStep, ca = cosf(a), sa = sinf(a);
                float rr = x * ca + y * sa, tt = fabsf(-x * sa + y * ca);
                float dt = std::max(fabsf(rr - Rmax) - 1.3f * s, tt - 0.45f * s);
                o.over(gMix(ringCol, white, 0.4f), 0.32f * gSat(0.5f - dt) * (0.3f + 0.7f * zc));
            }
            // 4 distance ring (dashed when erasing)
            float cov = gSat(0.5f - dRing);
            if (L.eraser) cov *= gSmooth(-0.25f, 0.25f, sinf(th * 9.f + spin * 2.f));
            o.over(gMix(ringCol, white, 0.25f * lit), cov * (0.55f + 0.45f * lit));
            // 5 reticle arrows
            o.over(gMix(ringCol, white, 0.55f), gSat(0.5f - dArr) * (0.65f + 0.35f * near_));
            if (beam) {
                // 6 tilt beam: tapered, fades towards the cap
                o.over(beamCol, gSat(0.5f - dBeam) * (0.9f - 0.45f * tb));
                // 7 chevrons flowing towards the tip
                float uu = u - bStart;
                if (uu > 0 && uu < bLen && bLen > sp * 1.2f && fabsf(v) < chevH + 2) {
                    float w = fmodf(uu + phase, sp); if (w < 0) w += sp;
                    float cu = w - sp * 0.5f;
                    float dc = std::min(gSeg(cu, v, -chevH * 0.5f, 0, chevH * 0.5f, chevH),
                                        gSeg(cu, v, -chevH * 0.5f, 0, chevH * 0.5f, -chevH)) - chevW;
                    float fade = gSmooth(0, 5 * s, uu) * gSmooth(0, 8 * s, bLen - uu);
                    o.over(black, gSat(0.5f - (dc - 0.9f * s)) * fade * 0.35f);   // dark outline
                    o.over(gMix(beamCol, white, 0.75f), gSat(0.5f - dc) * fade);
                }
                // 8 cap marker: where the top of the Pencil is
                o.over(gMix(B, white, 0.4f), gSat(0.5f - dCap) * 0.85f);
            }
            // 9 centre: dark rim + bright dot = exact hotspot
            o.over(black, gSat(0.5f - (d - 2.7f * s)) * 0.55f);
            o.over(white, gSat(0.5f - dDot));

            float op = L.opacity;
            row[i] = ((uint32_t)(gSat(o.a * op) * 255) << 24) | ((uint32_t)(gSat(o.r * op) * 255) << 16) |
                     ((uint32_t)(gSat(o.g * op) * 255) << 8) | (uint32_t)(gSat(o.b * op) * 255);
        }
    }
}

// Big ghosts (large size setting on a high-DPI screen) are split into row bands across cores.
static void ghostShade(uint32_t* px, int size, const GhostLook& L) {
    int bands = size * size > 120000 ? (int)std::min<unsigned>(8, std::max(1u, std::thread::hardware_concurrency() / 2)) : 1;
    if (L.style == 0 || bands <= 1) { ghostShadeRows(px, size, L, 0, size); return; } // classic ignores bands
    std::vector<std::thread> t;
    for (int b = 1; b < bands; b++) t.emplace_back(ghostShadeRows, px, size, std::cref(L), size * b / bands, size * (b + 1) / bands);
    ghostShadeRows(px, size, L, 0, size / bands);
    for (auto& th : t) th.join();
}

static struct GhostCanvas { HDC mem = nullptr; HBITMAP bmp = nullptr; HGDIOBJ old = nullptr; uint32_t* px = nullptr; int size = 0; } g_gc;
static uint32_t* ghostCanvas(int size) {
    if (g_gc.size == size && g_gc.px) return g_gc.px;
    if (g_gc.mem) { SelectObject(g_gc.mem, g_gc.old); DeleteObject(g_gc.bmp); DeleteDC(g_gc.mem); }
    HDC screen = GetDC(nullptr); g_gc.mem = CreateCompatibleDC(screen); ReleaseDC(nullptr, screen);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = size; bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    g_gc.bmp = CreateDIBSection(g_gc.mem, &bi, DIB_RGB_COLORS, (void**)&g_gc.px, nullptr, 0);
    g_gc.old = SelectObject(g_gc.mem, g_gc.bmp); g_gc.size = size;
    return g_gc.px;
}

static GhostLook ghostLookFor(const GhostState& s, const Config& c, float dpiScale) {
    GhostLook L;
    L.style = c.ghostStyle; L.scale = dpiScale * c.ghostSize; L.z = s.z;
    L.tilt = s.tilt; L.alt = s.alt; L.az = s.az; L.eraser = s.eraser;
    L.anim = c.ghostAnim; L.showTilt = c.ghostTilt;
    L.colA = c.ghostColor; L.colB = c.ghostColor2; L.eraserCol = c.eraserColor; L.opacity = c.ghostOpacity;
    L.time = (float)((double)(nowUs() % 3600000000ull) * 1e-6);
    return L;
}

static float monitorHz(HMONITOR hm) {
    static HMONITOR last = nullptr; static float hz = 60; static uint64_t at = 0;
    uint64_t now = nowUs();
    if (hm == last && now - at < 2000000) return hz;
    last = hm; at = now; hz = 60;
    MONITORINFOEXW mi{}; mi.cbSize = sizeof mi; DEVMODEW dm{}; dm.dmSize = sizeof dm;
    if (GetMonitorInfoW(hm, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        hz = clampf((float)dm.dmDisplayFrequency, 30, 500);
    return hz;
}

// One ghost frame. Called once per monitor refresh while the ghost is visible (see the main loop).
static void ghostFrame(HWND w) {
    static bool shown = false, ticking = false;
    static uint64_t lastShade = 0, shadeCost = 0, statAt = 0; static int lastSize = 0;
    static uint32_t statFrames = 0, statShades = 0; static uint64_t lastSig = 0;
    GhostState s; { std::lock_guard<std::mutex> l(g_ghostMx); s = g_ghost; }
    if (!s.visible) {
        if (shown) { ShowWindow(w, SW_HIDE); shown = false; }
        if (ticking) { CancelWaitableTimer(g_ghostTimer); ticking = false; }
        return;
    }
    Config c = cfg();
    uint64_t now = nowUs();
    // glide: continue along the Pencil's velocity until the next sample, for at most a bit over one sample gap
    float ex = 0;
    if (c.ghostGlide && !s.pinned) ex = std::min((float)(now - s.tUs) * 1e-6f, 1.25f * clampf(s.interval, 0.004f, 0.025f));
    float gx = s.x + s.vx * ex, gy = s.y + s.vy * ex;
    int ix = (int)floorf(gx), iy = (int)floorf(gy);
    UINT dpi = 96, dx, dy; HMONITOR hm = MonitorFromPoint({ ix, iy }, MONITOR_DEFAULTTONEAREST);
    if (SUCCEEDED(GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy))) dpi = dx;
    float hz = monitorHz(hm);
    GhostLook L = ghostLookFor(s, c, dpi / 96.f);
    L.ox = gx - ix; L.oy = gy - iy;
    int size = ghostCanvasSize(L);
    POINT src{ 0, 0 }, dst{ ix - size / 2, iy - size / 2 }; SIZE sz{ size, size };
    bool styleChanged = g_ghostStyleDirty.exchange(false);
    bool animate = c.ghostAnim && c.ghostStyle == 1; // natural and classic are still images
    // skip frames that would be pixel-identical (Pencil held still)
    uint64_t sig = ((uint64_t)(uint32_t)ix << 40) ^ ((uint64_t)(uint32_t)iy << 20) ^ (uint64_t)(L.ox * 8) ^ ((uint64_t)(L.oy * 8) << 4) ^
                   ((uint64_t)(s.z * 256) << 8) ^ ((uint64_t)((s.alt + 4) * 512) << 28) ^ ((uint64_t)((s.az + 4) * 512) << 44) ^ (s.eraser ? 1ull << 63 : 0) ^
                   (animate ? now / 8000 * 0x9E3779B97F4A7C15ull : 0);
    if (sig != lastSig || styleChanged || size != lastSize || !shown) {
        lastSig = sig;
        // re-shading may use about a quarter of one core; when the look is expensive (rich style at a
        // big size) frames in between only move the finished image
        if (styleChanged || size != lastSize || !shown || now - lastShade >= std::min<uint64_t>(16000, shadeCost * 4)) {
            ghostShade(ghostCanvas(size), size, L);
            uint64_t cost = nowUs() - now; shadeCost = shadeCost ? (shadeCost * 3 + cost) / 4 : cost;
            lastShade = now; lastSize = size; statShades++;
            HDC screen = GetDC(nullptr);
            BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            UpdateLayeredWindow(w, screen, &dst, &sz, g_gc.mem, &src, 0, &bf, ULW_ALPHA);
            ReleaseDC(nullptr, screen);
        } else {
            UpdateLayeredWindow(w, nullptr, &dst, nullptr, nullptr, nullptr, 0, nullptr, 0); // move only
        }
        statFrames++;
    }
    if (!shown) { ShowWindow(w, SW_SHOWNOACTIVATE); shown = true; statAt = now; statFrames = statShades = 0; g_ghostSamples = 0; }
    if (now - statAt > 5000000) { // what the hover pipeline really delivers, for troubleshooting "it feels like 60 Hz"
        float dt = (now - statAt) * 1e-6f;
        logf("ghost: %.0f hover samples/s from the iPad, drawn %.0f fps (%.0f shaded, %.2f ms each), monitor %.0f Hz", g_ghostSamples.exchange(0) / dt, statFrames / dt, statShades / dt, shadeCost / 1000.0, hz);
        statAt = now; statFrames = statShades = 0;
    }
    // next tick on a fixed schedule (not "now + interval"), so work and wake-up latency don't lower the rate
    static uint64_t nextTick = 0;
    uint64_t period = (uint64_t)(1e6 / hz), t = nowUs();
    nextTick = (nextTick + period > t && nextTick <= t + period) ? nextTick + period : t + period;
    LARGE_INTEGER due; due.QuadPart = -(LONGLONG)std::max<uint64_t>(3000, (nextTick - t) * 10);
    SetWaitableTimer(g_ghostTimer, &due, 0, nullptr, nullptr, FALSE); ticking = true;
}

static LRESULT CALLBACK ghostProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_GHOST) { g_ghostPending = false; ghostFrame(w); return 0; } // show / hide; frames follow from the tick
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(w, m, wp, lp);
}

// Writes raw premultiplied BGRA frames of the ghost for offline review: pero-host.exe --ghost-shot=DIR
static int ghostShot(const std::wstring& dir) {
    struct Case { const char* name; int style; float z, alt, az; bool tilt, eraser; float t; };
    Case cases[] = {
        { "far_vertical", 1, 0.95f, 1.55f, 0.f, true, false, 0.0f },
        { "mid_lean_right", 1, 0.5f, 0.75f, 0.35f, true, false, 0.2f },
        { "near_lean_down_left", 1, 0.08f, 0.55f, 2.4f, true, false, 0.4f },
        { "flat_lean_up", 1, 0.3f, 0.32f, -1.9f, true, false, 0.6f },
        { "eraser_mid", 1, 0.45f, 0.8f, 0.9f, true, true, 0.8f },
        { "no_tilt_data", 1, 0.6f, 1.57f, 0.f, false, false, 1.0f },
        { "classic", 0, 0.5f, 1.57f, 0.f, false, false, 0.f },
        { "nat_a_vertical", 2, 0.9f, 1.55f, 0.f, true, false, 0 }, { "nat_b_slight", 2, 0.6f, 1.25f, 0.6f, true, false, 0 },
        { "nat_c_writing", 2, 0.4f, 0.95f, 0.6f, true, false, 0 }, { "nat_d_lean", 2, 0.25f, 0.7f, 2.3f, true, false, 0 },
        { "nat_e_flat", 2, 0.05f, 0.35f, -2.0f, true, false, 0 }, { "nat_f_eraser", 2, 0.4f, 0.8f, -0.9f, true, true, 0 },
        { "nat_g_eraser_up", 2, 0.6f, 1.55f, 0.f, true, true, 0 },
    };
    Config c = cfg();
    for (auto& k : cases) {
        GhostState s{ 0, 0, k.z, k.alt, k.az, true, k.eraser, k.tilt };
        GhostLook L = ghostLookFor(s, c, 1.5f); L.style = k.style; L.time = k.t;
        int size = ghostCanvasSize(L);
        std::vector<uint32_t> buf((size_t)size * size);
        uint64_t t0 = nowUs();
        for (int r = 0; r < 20; r++) ghostShade(buf.data(), size, L);
        logf("ghost-shot %s: %dx%d, %.2f ms/frame", k.name, size, size, (nowUs() - t0) / 20000.0);
        std::wstring p = dir + L"\\" + std::wstring(k.name, k.name + strlen(k.name)) + L"_" + std::to_wstring(size) + L".raw";
        FILE* f = nullptr; _wfopen_s(&f, p.c_str(), L"wb");
        if (f) { fwrite(buf.data(), 4, buf.size(), f); fclose(f); }
    }
    return 0;
}

// ================================================================ local hub (settings app + Blender Link)
// 127.0.0.1 only. Line protocol, see PROTOCOL.md "Local hub".
static std::mutex g_hubMx;
static std::vector<SOCKET> g_hubClients;
static std::set<SOCKET> g_blenderClients; // clients that said "hello blender"
// Blender Link can ask for Blender's own brush cursor to follow the hovering Pencil ("blender <pid> cursor=1").
// Over that Blender's windows the pen then hovers for real even in ghost mode and the ghost stays hidden, so
// there is exactly one circle on screen.
static std::map<SOCKET, DWORD> g_blenderCursorPids; // guarded by g_hubMx
static std::atomic<int> g_blenderCursorCount{ 0 };
static void hubDropBlender(SOCKET c) { // g_hubMx held
    g_blenderClients.erase(c);
    if (g_blenderCursorPids.erase(c)) g_blenderCursorCount = (int)g_blenderCursorPids.size();
}
static bool overBlenderWithOwnCursor(POINT pt) { // pen thread only
    if (g_blenderCursorCount.load() == 0) return false;
    static uint64_t at = 0; static bool res = false;
    LARGE_INTEGER q; QueryPerformanceCounter(&q); uint64_t now = (uint64_t)q.QuadPart;
    if (at && now - at < (uint64_t)g_qpf.QuadPart / 50) return res; // look the window up 50 times a second at most
    at = now; res = false;
    HWND h = WindowFromPoint(pt); if (h) h = GetAncestor(h, GA_ROOT);
    DWORD pid = 0; if (h) GetWindowThreadProcessId(h, &pid);
    if (pid) { std::lock_guard<std::mutex> lk(g_hubMx); for (auto& kv : g_blenderCursorPids) if (kv.second == pid) res = true; }
    return res;
}
static void hubBroadcast(const std::string& line) {
    std::string l = line; l.push_back('\n');
    std::lock_guard<std::mutex> lk(g_hubMx);
    for (size_t i = 0; i < g_hubClients.size();) {
        int k = send(g_hubClients[i], l.data(), (int)l.size(), 0);
        if (k == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) { hubDropBlender(g_hubClients[i]); closesocket(g_hubClients[i]); g_hubClients.erase(g_hubClients.begin() + i); }
        else i++;
    }
}
static bool hubHasClients() { std::lock_guard<std::mutex> lk(g_hubMx); return !g_hubClients.empty(); }

// ================================================================ input actions
static std::vector<WORD> parseKeys(const std::string& s) {
    static const std::map<std::string, WORD> names = {
        { "ctrl", VK_CONTROL }, { "control", VK_CONTROL }, { "shift", VK_SHIFT }, { "alt", VK_MENU }, { "win", VK_LWIN },
        { "space", VK_SPACE }, { "tab", VK_TAB }, { "esc", VK_ESCAPE }, { "escape", VK_ESCAPE }, { "enter", VK_RETURN },
        { "return", VK_RETURN }, { "backspace", VK_BACK }, { "delete", VK_DELETE }, { "del", VK_DELETE }, { "insert", VK_INSERT },
        { "home", VK_HOME }, { "end", VK_END }, { "pageup", VK_PRIOR }, { "pagedown", VK_NEXT },
        { "up", VK_UP }, { "down", VK_DOWN }, { "left", VK_LEFT }, { "right", VK_RIGHT },
        { "plus", VK_OEM_PLUS }, { "minus", VK_OEM_MINUS }, { "numplus", VK_ADD }, { "numminus", VK_SUBTRACT },
        { "num0", VK_NUMPAD0 }, { "num1", VK_NUMPAD1 }, { "num2", VK_NUMPAD2 }, { "num3", VK_NUMPAD3 }, { "num4", VK_NUMPAD4 },
        { "num5", VK_NUMPAD5 }, { "num6", VK_NUMPAD6 }, { "num7", VK_NUMPAD7 }, { "num8", VK_NUMPAD8 }, { "num9", VK_NUMPAD9 },
    };
    std::vector<WORD> v; size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find('+', i + 1); if (j == std::string::npos) j = s.size(); // "+" alone as a key is "plus"
        std::string k = lower(s.substr(i, j - i));
        auto it = names.find(k);
        if (it != names.end()) v.push_back(it->second);
        else if (k.size() > 1 && k[0] == 'f' && isdigit((unsigned char)k[1])) v.push_back((WORD)(VK_F1 + atoi(k.c_str() + 1) - 1));
        else if (k.size() == 1) {
            // virtual-key codes, independent of the active keyboard layout (shortcuts are bound to VKs)
            char ch = k[0];
            static const std::map<char, WORD> punct = { { '[', VK_OEM_4 }, { ']', VK_OEM_6 }, { ';', VK_OEM_1 }, { '\'', VK_OEM_7 },
                { ',', VK_OEM_COMMA }, { '.', VK_OEM_PERIOD }, { '/', VK_OEM_2 }, { '\\', VK_OEM_5 }, { '`', VK_OEM_3 },
                { '-', VK_OEM_MINUS }, { '=', VK_OEM_PLUS }, { '+', VK_OEM_PLUS } };
            if (ch >= 'a' && ch <= 'z') v.push_back((WORD)toupper(ch));
            else if (ch >= '0' && ch <= '9') v.push_back((WORD)ch);
            else if (punct.count(ch)) v.push_back(punct.at(ch));
        }
        i = j + 1;
    }
    return v;
}
static void sendKeys(const std::vector<WORD>& v, bool down) {
    std::vector<INPUT> in;
    if (down) for (WORD k : v) { INPUT i{}; i.type = INPUT_KEYBOARD; i.ki.wVk = k; in.push_back(i); }
    else for (auto it = v.rbegin(); it != v.rend(); ++it) { INPUT i{}; i.type = INPUT_KEYBOARD; i.ki.wVk = *it; i.ki.dwFlags = KEYEVENTF_KEYUP; in.push_back(i); }
    if (g_dry) { logf("dry: keys %s (%zu)", down ? "down" : "up", v.size()); return; }
    if (!in.empty()) SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}
static void mouseAbs(POINT p) { // absolute move in virtual-desktop space
    if (g_dry) return;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN) - 1), vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN) - 1);
    INPUT i{}; i.type = INPUT_MOUSE;
    i.mi.dx = (LONG)((p.x - vx) * 65535LL / vw); i.mi.dy = (LONG)((p.y - vy) * 65535LL / vh);
    i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &i, sizeof i);
}
static void mouseFlags(DWORD f, int data = 0) {
    if (g_dry) { logf("dry: mouse 0x%lx %d", f, data); return; }
    INPUT i{}; i.type = INPUT_MOUSE; i.mi.dwFlags = f; i.mi.mouseData = (DWORD)data; SendInput(1, &i, sizeof i);
}
static void mouseRel(int dx, int dy) { if (g_dry || (!dx && !dy)) return; INPUT i{}; i.type = INPUT_MOUSE; i.mi.dx = dx; i.mi.dy = dy; i.mi.dwFlags = MOUSEEVENTF_MOVE; SendInput(1, &i, sizeof i); }

// global pen modifiers that actions can flip
static std::atomic<bool> g_eraserToggle{ false }, g_eraserHold{ false }, g_barrelHold{ false };
static std::atomic<int> g_penInRangeAt{ 0 }; // seconds-ish timestamp of last pen activity, for mouse actions
static std::atomic<long> g_lastPenX{ 0 }, g_lastPenY{ 0 };
static std::atomic<bool> g_statusDirty{ true };

static void runAction(const std::string& act, bool down) {
    std::string a = act; size_t colon = a.find(':');
    std::string kind = lower(colon == std::string::npos ? a : a.substr(0, colon)), arg = colon == std::string::npos ? "" : a.substr(colon + 1);
    if (kind.empty() || kind == "none") return;
    if (kind == "keys") sendKeys(parseKeys(arg), down);
    else if (kind == "mouse") {
        std::string b = lower(arg);
        if (down && (GetTickCount() / 1000 - g_penInRangeAt) < 3) mouseAbs({ g_lastPenX, g_lastPenY });
        if (b == "left") mouseFlags(down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
        else if (b == "middle") mouseFlags(down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP);
        else mouseFlags(down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP);
    }
    else if (kind == "eraser") { if (down) { g_eraserToggle = !g_eraserToggle; g_statusDirty = true; } }
    else if (kind == "eraser-hold") { g_eraserHold = down; g_statusDirty = true; }
    else if (kind == "barrel") g_barrelHold = down;
    else if (kind == "blender") { if (down) hubBroadcast("op " + arg); }
    else if (kind == "run") { if (down && !g_dry) ShellExecuteW(nullptr, L"open", widen(arg).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }
    else if (kind == "text") { if (down && !g_dry) for (wchar_t ch : widen(arg)) { INPUT in[2]{}; in[0].type = in[1].type = INPUT_KEYBOARD; in[0].ki.wScan = in[1].ki.wScan = ch; in[0].ki.dwFlags = KEYEVENTF_UNICODE; in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP; SendInput(2, in, sizeof(INPUT)); } }
}

// ================================================================ pen injection
// One Euro filter (Casiez, Roussel, Vogel 2012): a low-pass whose cutoff rises with speed. Holding the Pencil
// still, hover noise is smoothed hard; moving fast, the filter opens up, so there is almost no lag.
struct OneEuro {
    float x = 0, dx = 0; bool init = false;
    static float alpha(float cutoff, float dt) { float tau = 1.f / (6.2831853f * cutoff); return 1.f / (1.f + tau / dt); }
    float step(float v, float dt, float minCutoff, float beta) {
        if (!init) { x = v; dx = 0; init = true; return v; }
        float d = (v - x) / dt; dx += alpha(1.f, dt) * (d - dx);
        x += alpha(minCutoff + beta * fabsf(dx), dt) * (v - x);
        return x;
    }
};

struct PenInjector {
    HSYNTHETICPOINTERDEVICE dev = nullptr;
    bool inRange = false, contact = false, eraserSession = false;
    POINT last{}, saved{}; bool haveSaved = false;
    float smP = 0, smX = 0, smY = 0; bool smInit = false;
    uint64_t injected = 0, failures = 0, retried = 0;
    uint64_t lastHub = 0;
    OneEuro hovX, hovY, hovZ, hovTx, hovTy; uint32_t hovT = 0; bool hovOn = false;
    // tilt while drawing
    OneEuro ctFx, ctFy; float ctX = 0, ctY = 0, ctRawX = 0, ctRawY = 0; uint32_t ctT = 0; bool ctOn = false;
    struct StrokeStats { uint32_t n = 0, jumps = 0, est = 0, finger = 0, jumpsFinger = 0, jumpsEst = 0, flips = 0, logged = 0, t0 = 0; float maxJump = 0, maxFlip = 0; } stroke;
    bool ctEst = false;
    bool overBlender = false;

    // The Pencil's tilt is sensed capacitively near the tip, and a finger close to it (or a screen edge) can
    // throw the reading off for a few samples. A real Pencil cannot rotate that fast, so the tilt vector is
    // slew-limited and lightly smoothed. Position and pressure are untouched.
    void steadyTilt(const Config& c, PenSample& s) {
        float l = cosf(s.alt), tx = l * cosf(s.az), ty = l * sinf(s.az);
        float dt = (float)(uint32_t)(s.t - ctT) * 1e-6f; ctT = s.t;
        stroke.n++; if (s.flags & F_TILT_EST) stroke.est++; if (s.flags & F_FINGER) stroke.finger++;
        const bool est = (s.flags & F_TILT_EST) != 0;
        if (!ctOn || dt <= 0 || dt > 0.15f) { ctX = ctRawX = tx; ctY = ctRawY = ty; ctFx = ctFy = OneEuro(); ctOn = true; ctEst = est; stroke.t0 = s.t; return; }
        dt = std::max(dt, 1.f / 1000);
        float jump = sqrtf((tx - ctRawX) * (tx - ctRawX) + (ty - ctRawY) * (ty - ctRawY));
        const bool fast = jump / dt > 14.f && jump > 0.06f; // faster than a hand can turn a pen
        const bool flip = est != ctEst;                      // iPadOS switched between measuring and guessing
        if (fast) {
            stroke.jumps++; stroke.maxJump = std::max(stroke.maxJump, jump);
            if (s.flags & F_FINGER) stroke.jumpsFinger++; if (est) stroke.jumpsEst++;
        }
        if (flip) { stroke.flips++; stroke.maxFlip = std::max(stroke.maxFlip, jump); }
        if ((fast || (flip && jump > 0.02f)) && stroke.logged < 8) { // the first few go to the log in full
            stroke.logged++;
            float pl = std::min(1.f, sqrtf(ctRawX * ctRawX + ctRawY * ctRawY));
            logf("  tilt %s at %.2f s: altitude %.0f -> %.0f deg, azimuth %.0f -> %.0f deg, estimated %d -> %d, finger %d",
                 fast ? "jump" : "step", (uint32_t)(s.t - stroke.t0) * 1e-6f, acosf(pl) * 57.29578f, s.alt * 57.29578f,
                 atan2f(ctRawY, ctRawX) * 57.29578f, s.az * 57.29578f, (int)ctEst, (int)est, (s.flags & F_FINGER) ? 1 : 0);
        }
        ctRawX = tx; ctRawY = ty; ctEst = est;
        if (c.tiltSteady <= 0.001f) return;
        // tilt-vector units per second (1 ~ upright to flat). The "estimated" flag is not used to tighten this:
        // some Pencil / iPad pairs report every tilt sample as estimated, so it only goes into the stroke log.
        float maxStep = 14.f * dt;
        float dx = tx - ctX, dy = ty - ctY, d = sqrtf(dx * dx + dy * dy);
        if (d > maxStep) { dx *= maxStep / d; dy *= maxStep / d; }
        ctX += dx; ctY += dy;
        float minCut = 12.f * powf(0.08f, c.tiltSteady);
        float fx = ctFx.step(ctX, dt, minCut, 8.f), fy = ctFy.step(ctY, dt, minCut, 8.f);
        float h = std::min(1.f, sqrtf(fx * fx + fy * fy));
        s.alt = acosf(h); if (h > 1e-4f) s.az = atan2f(fy, fx);
    }
    void endStroke() {
        if (stroke.n && (stroke.jumps || stroke.est || stroke.finger))
            logf("stroke: %u samples, tilt jumps %u (max %.0f deg; %u with a finger down, %u while estimated), tilt estimated on %u (switched %u times, max step %.0f deg), finger on glass on %u",
                 stroke.n, stroke.jumps, asinf(std::min(1.f, stroke.maxJump)) * 57.29578f, stroke.jumpsFinger, stroke.jumpsEst, stroke.est,
                 stroke.flips, asinf(std::min(1.f, stroke.maxFlip)) * 57.29578f, stroke.finger);
        stroke = StrokeStats(); ctOn = false;
    }

    // Smooths a hover sample in place: position in screen pixels, hover distance and tilt (as a vector,
    // so the direction never wraps). Stroke samples are never touched.
    void smoothHover(const Config& c, const PenSample& s, float& x, float& y, float& z, float& alt, float& az) {
        if (c.hoverSmooth <= 0.001f) { hovOn = false; return; }
        float dt = (float)(uint32_t)(s.t - hovT) * 1e-6f; hovT = s.t;
        if (!hovOn || dt <= 0 || dt > 0.15f) { hovX = hovY = hovZ = hovTx = hovTy = OneEuro(); hovOn = true; dt = 1.f / 120; }
        dt = std::max(dt, 1.f / 1000);
        // 0..1 -> cutoff at rest from ~9 Hz (barely there) down to ~0.35 Hz (very steady)
        float minCut = 9.f * powf(0.04f, c.hoverSmooth);
        x = hovX.step(x, dt, minCut, 0.02f);              // beta per px/s: at 500 px/s the cutoff is +10 Hz
        y = hovY.step(y, dt, minCut, 0.02f);
        z = hovZ.step(z, dt, minCut * 1.5f, 2.f);
        if (s.flags & F_TILT) {
            float l = cosf(alt), tx = hovTx.step(l * cosf(az), dt, minCut * 0.8f, 6.f), ty = hovTy.step(l * sinf(az), dt, minCut * 0.8f, 6.f);
            float h = std::min(1.f, sqrtf(tx * tx + ty * ty));
            alt = acosf(h); if (h > 1e-4f) az = atan2f(ty, tx);
        }
    }

    bool init() {
        if (g_dry) return true;
        dev = CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
        if (!dev) logf("CreateSyntheticPointerDevice(pen) failed: %lu", GetLastError());
        return dev != nullptr;
    }
    void inject(POINT pt, POINTER_FLAGS flags, POINTER_BUTTON_CHANGE_TYPE change, const PenSample* s, bool eraser, float pressure) {
        POINTER_TYPE_INFO ti{}; ti.type = PT_PEN;
        POINTER_PEN_INFO& p = ti.penInfo;
        p.pointerInfo.pointerType = PT_PEN;
        p.pointerInfo.ptPixelLocation = toInjectSpace(pt);
        p.pointerInfo.pointerFlags = flags;
        p.pointerInfo.ButtonChangeType = change;
        p.penMask = PEN_MASK_PRESSURE;
        if (eraser) p.penFlags |= (flags & POINTER_FLAG_INCONTACT) ? PEN_FLAG_ERASER : PEN_FLAG_INVERTED;
        if (flags & POINTER_FLAG_INCONTACT) p.pressure = (UINT32)std::max(1.f, pressure * 1024.f);
        if (s) {
            if ((s->flags & F_BARREL) || g_barrelHold) p.penFlags |= PEN_FLAG_BARREL;
            if ((s->flags & F_TILT) && cfg().tilt) {
                float ta = tanf(std::max(0.02f, s->alt));
                int tx = (int)lroundf(atanf(cosf(s->az) / ta) * 57.29578f);
                int ty = (int)lroundf(atanf(sinf(s->az) / ta) * 57.29578f);
                p.tiltX = std::max(-90, std::min(90, tx)); p.tiltY = std::max(-90, std::min(90, ty));
                p.penMask |= PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
            }
            if (s->flags & F_ROLL) {
                int deg = (int)lroundf(s->roll * 57.29578f) % 360; if (deg < 0) deg += 360;
                p.rotation = (UINT32)deg; p.penMask |= PEN_MASK_ROTATION;
            }
        }
        injected++;
        if (g_dry) {
            if (!(flags & POINTER_FLAG_UPDATE) || (injected % 50) == 0)
                logf("dry: pen %ld,%ld flags=0x%x pressure=%u tilt=%d,%d", pt.x, pt.y, (unsigned)flags, p.pressure, p.tiltX, p.tiltY);
            return;
        }
        BOOL ok = InjectSyntheticPointerInput(dev, &ti, 1);
        // A busy target (e.g. Blender mid-redraw) rejects frames with ERROR_INVALID_PARAMETER when several arrive
        // within a millisecond (network bunching). Give it a moment instead of dropping the point.
        for (int retry = 0; !ok && GetLastError() == ERROR_INVALID_PARAMETER && retry < 6; retry++) {
            Sleep(1); ok = InjectSyntheticPointerInput(dev, &ti, 1);
            if (ok) retried++;
        }
        if (!ok) {
            DWORD e = GetLastError();
            if (failures++ < 40)
                logf("InjectSyntheticPointerInput failed: %lu flags=0x%x at %ld,%ld (inject %ld,%ld) p=%u tilt=%d,%d rot=%u pen=0x%x mask=0x%x contact=%d range=%d fg=%p",
                     e, (unsigned)flags, pt.x, pt.y, p.pointerInfo.ptPixelLocation.x, p.pointerInfo.ptPixelLocation.y, p.pressure, p.tiltX, p.tiltY,
                     p.rotation, p.penFlags, p.penMask, contact, inRange, (void*)GetForegroundWindow());
        }
    }
    void enterRange(POINT pt, const PenSample* s, bool eraser) {
        if (cfg().restoreCursor && !haveSaved) { GetCursorPos(&saved); haveSaved = true; }
        eraserSession = eraser;
        inject(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, POINTER_CHANGE_NONE, s, eraser, 0);
        inRange = true;
    }
    void leave() {
        if (contact) { inject(last, POINTER_FLAG_INRANGE | POINTER_FLAG_UP, POINTER_CHANGE_FIRSTBUTTON_UP, nullptr, eraserSession, 0); contact = false; }
        if (inRange) { inject(last, POINTER_FLAG_UPDATE, POINTER_CHANGE_NONE, nullptr, eraserSession, 0); inRange = false; }
        if (haveSaved) { if (!g_dry) SetCursorPos(saved.x, saved.y); haveSaved = false; }
    }
    void apply(const PenSample& s0) {
        Config c = cfg();
        PenSample s = s0;
        bool wantContact = (s.flags & F_CONTACT) != 0;
        bool wantRange = (s.flags & (F_RANGE | F_CONTACT)) != 0 && (c.hoverMode != 2 || wantContact);
        // optional smoothing (adds a little lag, off by default)
        if (!smInit || !(contact || inRange)) { smX = s.x; smY = s.y; smP = s.pressure; smInit = true; }
        smX = smX * c.posSmooth + s.x * (1 - c.posSmooth); smY = smY * c.posSmooth + s.y * (1 - c.posSmooth);
        if (wantContact && contact) smP = smP * c.pSmooth + s.pressure * (1 - c.pSmooth); else smP = s.pressure;
        POINT pt = mapPoint(smX, smY);
        if (wantContact && (s.flags & F_TILT)) steadyTilt(c, s); else if (!wantContact && ctOn) endStroke();
        float pressure = wantContact ? mapPressure(smP) : 0;
        bool eraser = (s.flags & F_ERASER) || g_eraserToggle || g_eraserHold;
        // hover only: adaptive smoothing so the ghost (and real pen hover) doesn't tremble
        float hx = (float)pt.x, hy = (float)pt.y, hz = s.z, halt = s.alt, haz = s.az;
        if (wantRange && !wantContact) {
            RECT r = target();
            hx = r.left + clampf(smX, 0, 1) * (r.right - r.left - 1); hy = r.top + clampf(smY, 0, 1) * (r.bottom - r.top - 1);
            smoothHover(c, s, hx, hy, hz, halt, haz);
            if (!contact) pt = { (LONG)lroundf(hx), (LONG)lroundf(hy) }; // the lift itself stays at the raw spot
        } else hovOn = false;
        if (wantRange) { g_lastPenX = pt.x; g_lastPenY = pt.y; g_penInRangeAt = (int)(GetTickCount() / 1000); }
        // ghost mode, but the Pencil is over a Blender that wants its own brush cursor to follow: hover for real there
        int hov = c.hoverMode;
        if (hov == 0 && wantRange && overBlenderWithOwnCursor(pt)) hov = 1;
        if (wantRange && (hov != c.hoverMode) != overBlender) { overBlender = !overBlender; logf(overBlender ? "hover: real pen while over Blender" : "hover: back to the ghost"); }

        // eraser/tip switch only between proximity sessions, as on a real pen
        if (inRange && !contact && eraser != eraserSession) leave();
        if (wantContact) {
            if (!contact) {
                if (!inRange) enterRange(pt, &s, eraser);
                inject(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON | POINTER_FLAG_DOWN, POINTER_CHANGE_FIRSTBUTTON_DOWN, &s, eraserSession, pressure);
                contact = true;
            } else {
                inject(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON | POINTER_FLAG_UPDATE, POINTER_CHANGE_NONE, &s, eraserSession, pressure);
            }
            // while drawing the ghost normally hides (the app shows its own brush); optionally it stays,
            // pinned to the exact unsmoothed contact point
            postGhost((float)pt.x, (float)pt.y, 0, c.ghostContact && hov == 0, eraser, s.alt, s.az, (s.flags & F_TILT) != 0, true);
        } else {
            if (contact) {
                inject(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UP, POINTER_CHANGE_FIRSTBUTTON_UP, &s, eraserSession, 0);
                contact = false;
                if (hov != 1) { last = pt; leave(); }
            }
            if (wantRange) {
                if (hov == 1) {
                    if (!inRange) enterRange(pt, &s, eraser);
                    else inject(pt, POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE, POINTER_CHANGE_NONE, &s, eraserSession, 0);
                    postGhost((float)pt.x, (float)pt.y, s.z, false, eraser);
                } else {
                    if (inRange) leave(); // just left real hover (mode switched, or the Pencil moved off Blender)
                    postGhost(hx, hy, hz, true, eraser, halt, haz, (s.flags & F_TILT) != 0);
                }
            } else {
                if (inRange) { last = pt; leave(); }
                postGhost((float)pt.x, (float)pt.y, 0, false, eraser);
            }
        }
        last = pt;
        // live stream for the settings app and Blender Link (~240 Hz max)
        uint64_t now = nowUs();
        if (hubHasClients() && (now - lastHub > 4000 || wantContact != contact || !wantRange)) {
            lastHub = now;
            int tx = 0, ty = 0;
            if (s.flags & F_TILT) { float ta = tanf(std::max(0.02f, s.alt)); tx = (int)lroundf(atanf(cosf(s.az) / ta) * 57.29578f); ty = (int)lroundf(atanf(sinf(s.az) / ta) * 57.29578f); }
            char line[200];
            snprintf(line, sizeof line, "pen %ld %ld %.4f %.4f %.3f %d %d %d %d %d %.4f %.4f %d", pt.x, pt.y, s.pressure, pressure, s.z,
                     wantContact ? 1 : 0, wantRange ? 1 : 0, eraser ? 1 : 0, tx, ty, s.x, s.y,
                     ((s.flags & F_TILT_EST) ? 1 : 0) | ((s.flags & F_FINGER) ? 2 : 0));
            hubBroadcast(line);
        }
    }
    void reset() { leave(); postGhost(0, 0, 0, false, false); }
};

// ================================================================ finger input: touchscreen / trackpad / gestures
struct Contact { uint8_t id, phase; float x, y; };
struct FingerInput {
    HSYNTHETICPOINTERDEVICE touchDev = nullptr;
    std::set<uint8_t> down;          // contacts Windows currently knows as down
    // trackpad
    std::map<uint8_t, std::pair<float, float>> lastPos;
    uint64_t tapStart = 0; float tapMove = 0; int tapMaxFingers = 0;
    float scrollAcc = 0, hscrollAcc = 0, fracX = 0, fracY = 0;
    // gestures
    float pinchAcc = 0, panAccX = 0, panAccY = 0; bool dragHeld = false; POINT dragPos{};

    void touchscreen(const std::vector<Contact>& cs) {
        if (!touchDev && !g_dry) {
            touchDev = CreateSyntheticPointerDevice(PT_TOUCH, 10, POINTER_FEEDBACK_DEFAULT);
            if (!touchDev) { logf("CreateSyntheticPointerDevice(touch) failed: %lu", GetLastError()); return; }
        }
        std::vector<POINTER_TYPE_INFO> frame;
        for (auto& c : cs) {
            if (c.id >= 10) continue;
            POINTER_TYPE_INFO ti{}; ti.type = PT_TOUCH;
            POINTER_TOUCH_INFO& t = ti.touchInfo;
            t.pointerInfo.pointerType = PT_TOUCH; t.pointerInfo.pointerId = c.id;
            POINT pt = mapPoint(c.x, c.y);
            t.pointerInfo.ptPixelLocation = toInjectSpace(pt);
            t.touchMask = TOUCH_MASK_CONTACTAREA;
            t.rcContact = { t.pointerInfo.ptPixelLocation.x - 4, t.pointerInfo.ptPixelLocation.y - 4, t.pointerInfo.ptPixelLocation.x + 4, t.pointerInfo.ptPixelLocation.y + 4 };
            bool known = down.count(c.id) != 0;
            if (c.phase >= 2) { // up / cancel
                if (!known) continue;
                t.pointerInfo.pointerFlags = POINTER_FLAG_UP | (c.phase == 3 ? POINTER_FLAG_CANCELED : 0);
                down.erase(c.id);
            } else if (!known) {
                t.pointerInfo.pointerFlags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
                down.insert(c.id);
            } else {
                t.pointerInfo.pointerFlags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            }
            frame.push_back(ti);
        }
        if (frame.empty()) return;
        if (g_dry) { logf("dry: touch frame %zu contacts", frame.size()); return; }
        if (!InjectSyntheticPointerInput(touchDev, frame.data(), (UINT32)frame.size())) logf("touch inject failed: %lu", GetLastError());
    }
    void releaseTouch() {
        std::vector<Contact> up; for (uint8_t id : down) up.push_back({ id, 3, 0, 0 });
        if (!up.empty()) touchscreen(up);
    }

    void trackpad(const std::vector<Contact>& cs) {
        Config c = cfg(); RECT r = target();
        float w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
        int active = 0; float dx = 0, dy = 0; int moved = 0;
        bool anyDown = false;
        for (auto& k : cs) {
            if (k.phase == 0) anyDown = true;
            if (k.phase < 2) {
                active++;
                auto it = lastPos.find(k.id);
                if (it != lastPos.end()) { dx += k.x - it->second.first; dy += k.y - it->second.second; moved++; }
                lastPos[k.id] = { k.x, k.y };
            } else lastPos.erase(k.id);
        }
        if (anyDown && tapStart == 0) { tapStart = nowUs(); tapMove = 0; tapMaxFingers = 0; }
        tapMaxFingers = std::max(tapMaxFingers, active);
        if (moved) { dx /= moved; dy /= moved; tapMove += fabsf(dx) + fabsf(dy); }
        if (active == 1 && moved) {
            fracX += dx * w * c.trackpadSpeed; fracY += dy * h * c.trackpadSpeed;
            int ix = (int)fracX, iy = (int)fracY; fracX -= ix; fracY -= iy;
            mouseRel(ix, iy);
        } else if (active >= 2 && moved) {
            scrollAcc += dy * h * 3; hscrollAcc += -dx * w * 3;
            int v = (int)scrollAcc, hz = (int)hscrollAcc;
            if (v) { mouseFlags(MOUSEEVENTF_WHEEL, v); scrollAcc -= v; }
            if (hz) { mouseFlags(MOUSEEVENTF_HWHEEL, hz); hscrollAcc -= hz; }
        }
        if (active == 0 && tapStart) {
            bool tap = nowUs() - tapStart < 250000 && tapMove < 0.015f;
            if (tap && tapMaxFingers == 1) { mouseFlags(MOUSEEVENTF_LEFTDOWN); mouseFlags(MOUSEEVENTF_LEFTUP); }
            else if (tap && tapMaxFingers == 2) { mouseFlags(MOUSEEVENTF_RIGHTDOWN); mouseFlags(MOUSEEVENTF_RIGHTUP); }
            tapStart = 0;
        }
    }

    // kind 1 pinch (a = scale factor since last event), 2 pan (a, b = delta in active-area units); phase 0 begin 1 change 2 end
    void gesture(uint8_t kind, uint8_t phase, float a, float b, float cx, float cy) {
        Config c = cfg(); RECT r = target();
        POINT center = mapPoint(cx, cy);
        if (kind == 1 && c.pinchMode) {
            if (phase == 0) { pinchAcc = 0; mouseAbs(center); }
            if (a > 0) pinchAcc += logf(a);
            const float step = logf(1.12f);
            while (fabsf(pinchAcc) >= step) {
                bool in = pinchAcc > 0; pinchAcc += in ? -step : step;
                if (c.pinchMode == 1) { sendKeys({ VK_CONTROL }, true); mouseFlags(MOUSEEVENTF_WHEEL, in ? WHEEL_DELTA : -WHEEL_DELTA); sendKeys({ VK_CONTROL }, false); }
                else if (c.pinchMode == 2) mouseFlags(MOUSEEVENTF_WHEEL, in ? WHEEL_DELTA : -WHEEL_DELTA);
                else if (c.pinchMode == 3) { std::vector<WORD> k = { VK_CONTROL, (WORD)(in ? VK_OEM_PLUS : VK_OEM_MINUS) }; sendKeys(k, true); sendKeys(k, false); }
            }
        } else if (kind == 2 && c.panMode) {
            float w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
            if (c.panMode == 1) {
                if (phase == 0) { panAccX = panAccY = 0; mouseAbs(center); }
                panAccY += b * h * 2.5f; panAccX += -a * w * 2.5f;
                int v = (int)panAccY, hz = (int)panAccX;
                if (v) { mouseFlags(MOUSEEVENTF_WHEEL, v); panAccY -= v; }
                if (hz) { mouseFlags(MOUSEEVENTF_HWHEEL, hz); panAccX -= hz; }
            } else {
                if (phase == 0 && !dragHeld) {
                    dragPos = center; mouseAbs(dragPos); dragHeld = true; panAccX = panAccY = 0;
                    if (c.panMode == 3) sendKeys({ VK_SHIFT }, true);
                    if (c.panMode == 4) { sendKeys({ VK_SPACE }, true); mouseFlags(MOUSEEVENTF_LEFTDOWN); }
                    else mouseFlags(MOUSEEVENTF_MIDDLEDOWN);
                }
                if (dragHeld && phase == 1) {
                    panAccX += a * w; panAccY += b * h;
                    int ix = (int)panAccX, iy = (int)panAccY; panAccX -= ix; panAccY -= iy;
                    dragPos.x += ix; dragPos.y += iy; mouseAbs(dragPos);
                }
                if (dragHeld && phase == 2) endDrag();
            }
        }
    }
    void endDrag() {
        if (!dragHeld) return;
        Config c = cfg();
        if (c.panMode == 4) { mouseFlags(MOUSEEVENTF_LEFTUP); sendKeys({ VK_SPACE }, false); }
        else mouseFlags(MOUSEEVENTF_MIDDLEUP);
        if (c.panMode == 3) sendKeys({ VK_SHIFT }, false);
        dragHeld = false;
    }
    void reset() { releaseTouch(); endDrag(); lastPos.clear(); tapStart = 0; }
};

// ================================================================ Bonjour discovery (Windows built-in mDNS)
struct Candidate { std::string ip; uint16_t port; std::string name; uint64_t seen; };
static std::mutex g_candMx;
static std::vector<Candidate> g_cands;
static DNS_SERVICE_CANCEL g_browseCancel{};
static std::atomic<bool> g_browsing{ false };

static VOID WINAPI resolveCb(DWORD status, PVOID, PDNS_SERVICE_INSTANCE inst) {
    if (status == ERROR_SUCCESS && inst) {
        if (inst->ip4Address) {
            IN_ADDR a; a.S_un.S_addr = *inst->ip4Address; char ip[32]; inet_ntop(AF_INET, &a, ip, sizeof ip);
            std::string name = inst->pszInstanceName ? narrow(inst->pszInstanceName) : "";
            size_t dot = name.find("._pero"); if (dot != std::string::npos) name = name.substr(0, dot);
            std::lock_guard<std::mutex> l(g_candMx);
            bool found = false;
            for (auto& c : g_cands) if (c.ip == ip) { c.port = inst->wPort; c.seen = nowUs(); c.name = name; found = true; }
            if (!found) { g_cands.push_back({ ip, inst->wPort, name, nowUs() }); logf("bonjour: %s -> %s:%u", name.c_str(), ip, inst->wPort); }
        }
        DnsServiceFreeInstance(inst);
    }
}
static VOID WINAPI browseCb(DWORD status, PVOID, PDNS_RECORD rec) {
    if (status == ERROR_SUCCESS) {
        for (PDNS_RECORD r = rec; r; r = r->pNext) {
            if (r->wType != DNS_TYPE_PTR || !r->Data.PTR.pNameHost) continue;
            static DNS_SERVICE_CANCEL rc;
            DNS_SERVICE_RESOLVE_REQUEST rq{}; rq.Version = DNS_QUERY_REQUEST_VERSION1;
            rq.QueryName = r->Data.PTR.pNameHost; rq.pResolveCompletionCallback = resolveCb;
            DnsServiceResolve(&rq, &rc);
        }
    }
    if (rec) DnsRecordListFree(rec, DnsFreeRecordList);
}
static void startBrowse() {
    if (g_browsing.exchange(true)) DnsServiceBrowseCancel(&g_browseCancel); // restart: re-query the network
    DNS_SERVICE_BROWSE_REQUEST rq{}; rq.Version = DNS_QUERY_REQUEST_VERSION1;
    rq.QueryName = L"_pero._tcp.local"; rq.pBrowseCallback = browseCb;
    if (DnsServiceBrowse(&rq, &g_browseCancel) != DNS_REQUEST_PENDING) g_browsing = false;
}

// ================================================================ sockets
static void setNoDelay(SOCKET s) { BOOL on = TRUE; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof on); }
static SOCKET tcpConnect(const char* ip, uint16_t port, int timeoutMs) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); if (s == INVALID_SOCKET) return s;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) { closesocket(s); return INVALID_SOCKET; }
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    connect(s, (sockaddr*)&a, sizeof a);
    fd_set w, e; FD_ZERO(&w); FD_ZERO(&e); FD_SET(s, &w); FD_SET(s, &e);
    timeval tv{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    if (select(0, nullptr, &w, &e, &tv) <= 0 || FD_ISSET(s, &e)) { closesocket(s); return INVALID_SOCKET; }
    nb = 0; ioctlsocket(s, FIONBIO, &nb);
    setNoDelay(s);
    return s;
}
static bool sendAll(SOCKET s, const void* d, int n) {
    const char* p = (const char*)d;
    while (n > 0) { int k = send(s, p, n, 0); if (k <= 0) return false; p += k; n -= k; }
    return true;
}
static bool recvAll(SOCKET s, void* d, int n, int timeoutMs) {
    char* p = (char*)d; uint64_t end = nowUs() + timeoutMs * 1000ull;
    while (n > 0) {
        fd_set r; FD_ZERO(&r); FD_SET(s, &r);
        int64_t left = (int64_t)(end - nowUs()); if (left <= 0) return false;
        timeval tv{ (long)(left / 1000000), (long)(left % 1000000) };
        if (select(0, &r, nullptr, nullptr, &tv) <= 0) return false;
        int k = recv(s, p, n, 0); if (k <= 0) return false; p += k; n -= k;
    }
    return true;
}

// ================================================================ usbmux (Apple Mobile Device Service, 127.0.0.1:27015)
static std::string plistValue(const std::string& x, const std::string& key) {
    size_t k = x.find("<key>" + key + "</key>"); if (k == std::string::npos) return {};
    size_t a = x.find('>', x.find('<', k + key.size() + 11)); if (a == std::string::npos) return {};
    size_t b = x.find('<', a); if (b == std::string::npos) return {};
    return x.substr(a + 1, b - a - 1);
}
static std::vector<uint8_t> muxPacket(const std::string& plist, uint32_t tag) {
    std::vector<uint8_t> p(16 + plist.size()); uint32_t h[4] = { (uint32_t)p.size(), 1, 8, tag };
    memcpy(p.data(), h, 16); memcpy(p.data() + 16, plist.data(), plist.size()); return p;
}
static std::string muxPlist(const std::string& type, const std::string& extra) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>"
           "<key>BundleID</key><string>com.pero.host</string><key>ClientVersionString</key><string>pero-host 1.0</string>"
           "<key>MessageType</key><string>" + type + "</string>" + extra +
           "<key>ProgName</key><string>pero-host</string><key>kLibUSBMuxVersion</key><integer>3</integer></dict></plist>\n";
}
static bool muxRead(SOCKET s, std::string& plist, int timeoutMs) {
    uint32_t h[4]; if (!recvAll(s, h, 16, timeoutMs)) return false;
    if (h[0] < 16 || h[0] > 1 << 20) return false;
    plist.assign(h[0] - 16, 0); return h[0] == 16 || recvAll(s, &plist[0], (int)plist.size(), timeoutMs);
}
static std::atomic<bool> g_usbService{ false };
static std::atomic<int> g_usbDeviceCount{ 0 };
static std::atomic<int> g_usbCableCount{ 0 }; // Apple devices on USB as Windows sees them (works without Apple's service)

// Counts iPads/iPhones plugged in by cable (USB VID 05AC, PID 12xx, composite parent only).
// Lets the UI say "your iPad is on USB, install Apple Devices" instead of silently using Wi-Fi.
static int countAppleUsbDevices() {
    HDEVINFO h = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0; SP_DEVINFO_DATA d{ sizeof d };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(h, i, &d); i++) {
        wchar_t id[512]{}; DWORD type = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(h, &d, SPDRP_HARDWAREID, &type, (BYTE*)id, sizeof id - 4, nullptr)) continue;
        std::wstring hw(id);
        for (auto& ch : hw) ch = towupper(ch);
        if (hw.find(L"VID_05AC&PID_12") != std::wstring::npos && hw.find(L"&MI_") == std::wstring::npos) n++;
    }
    SetupDiDestroyDeviceInfoList(h);
    return n;
}

struct Usbmux {
    SOCKET listen = INVALID_SOCKET;
    std::string buf;
    std::map<int, uint64_t> usbDevices; // deviceId -> next connect attempt time
    uint64_t nextListenTry = 0;
    bool warned = false;

    void ensure() {
        if (listen != INVALID_SOCKET || nowUs() < nextListenTry) return;
        nextListenTry = nowUs() + 3000000;
        int cables = countAppleUsbDevices();
        if (g_usbCableCount.exchange(cables) != cables) {
            g_statusDirty = true;
            if (cables && !g_usbService) logf("usb: %d Apple device(s) on the cable, but Apple Mobile Device Service is missing: install 'Apple Devices' (Microsoft Store) to use USB", cables);
        }
        SOCKET s = tcpConnect("127.0.0.1", 27015, 300);
        if (s == INVALID_SOCKET) {
            if (!warned) { logf("usbmux: Apple Mobile Device Service not reachable (install 'Apple Devices' from Microsoft Store for USB)"); warned = true; }
            if (g_usbService.exchange(false)) g_statusDirty = true;
            return;
        }
        auto pk = muxPacket(muxPlist("Listen", ""), 1);
        std::string reply;
        if (!sendAll(s, pk.data(), (int)pk.size()) || !muxRead(s, reply, 1000) || plistValue(reply, "Number") != "0") { closesocket(s); return; }
        logf("usbmux: listening for devices");
        listen = s; buf.clear(); usbDevices.clear(); warned = false;
        if (!g_usbService.exchange(true)) g_statusDirty = true;
    }
    void onReadable() {
        char tmp[8192]; int k = recv(listen, tmp, sizeof tmp, 0);
        if (k <= 0) { closesocket(listen); listen = INVALID_SOCKET; usbDevices.clear(); g_usbDeviceCount = 0; g_usbService = false; g_statusDirty = true; logf("usbmux: listen connection lost"); return; }
        buf.append(tmp, k);
        while (buf.size() >= 16) {
            uint32_t len; memcpy(&len, buf.data(), 4); if (buf.size() < len) break;
            std::string pl = buf.substr(16, len - 16); buf.erase(0, len);
            std::string type = plistValue(pl, "MessageType");
            int id = atoi(plistValue(pl, "DeviceID").c_str());
            if (type == "Attached") {
                std::string ct = plistValue(pl, "ConnectionType");
                logf("usbmux: attached device %d (%s)", id, ct.c_str());
                if (ct == "USB") usbDevices[id] = 0;
            } else if (type == "Detached") {
                usbDevices.erase(id); logf("usbmux: detached device %d", id);
            }
            g_usbDeviceCount = (int)usbDevices.size(); g_statusDirty = true;
        }
    }
    int lastId = -1;   // device the last successful connectDevice() reached
    SOCKET connectDevice(uint16_t port) {
        for (auto& [id, next] : usbDevices) {
            if (nowUs() < next) continue;
            next = nowUs() + 1500000;
            SOCKET s = tcpConnect("127.0.0.1", 27015, 300); if (s == INVALID_SOCKET) continue;
            char extra[160]; snprintf(extra, sizeof extra, "<key>DeviceID</key><integer>%d</integer><key>PortNumber</key><integer>%d</integer>", id, (int)htons(port));
            auto pk = muxPacket(muxPlist("Connect", extra), 2);
            std::string reply;
            if (sendAll(s, pk.data(), (int)pk.size()) && muxRead(s, reply, 1500) && plistValue(reply, "Number") == "0") {
                setNoDelay(s); logf("usbmux: connected to device %d port %u", id, port); lastId = id; return s;
            }
            logf("usbmux: device %d refused port %u (Pero not open on the iPad?) result=%s", id, port, plistValue(reply, "Number").c_str());
            closesocket(s);
        }
        return INVALID_SOCKET;
    }
};

// One-shot usbmux connect to a port on a known device (used from the video thread).
static SOCKET muxConnectPort(int id, uint16_t port) {
    SOCKET s = tcpConnect("127.0.0.1", 27015, 300); if (s == INVALID_SOCKET) return s;
    char extra[160]; snprintf(extra, sizeof extra, "<key>DeviceID</key><integer>%d</integer><key>PortNumber</key><integer>%d</integer>", id, (int)htons(port));
    auto pk = muxPacket(muxPlist("Connect", extra), 3);
    std::string reply;
    if (sendAll(s, pk.data(), (int)pk.size()) && muxRead(s, reply, 1500) && plistValue(reply, "Number") == "0") { setNoDelay(s); return s; }
    closesocket(s); return INVALID_SOCKET;
}

// ================================================================ session with the iPad
enum Path { PATH_NONE = 0, PATH_USB = 1, PATH_UDP = 2, PATH_TCP = 3 };
static std::atomic<int> g_path{ PATH_NONE };
static std::atomic<float> g_rtt{ 0 };
static std::string g_peerName;
static std::mutex g_peerMx;
static std::atomic<bool> g_quit{ false }, g_settingsDirty{ true };
static std::mutex g_cmdMx;
static std::string g_connectIp; // "connect <ip>" from the settings app

struct Session {
    SOCKET tcp = INVALID_SOCKET, udp = INVALID_SOCKET;
    bool usb = false; int usbId = -1;
    uint32_t id = 0;
    std::string ip;
    std::vector<uint8_t> rx;
    uint32_t lastSeq = 0; bool haveSeq = false;
    uint64_t lastRx = 0, lastPing = 0, lastStatus = 0, lastUdpRx = 0;
    uint32_t pingId = 0;
    float rtt = 0;
    std::map<std::string, std::string> held; // trigger -> action currently held down
    bool active() const { return tcp != INVALID_SOCKET; }
};

static PenInjector g_pen;
static FingerInput g_finger;

static void postStatus() { if (g_trayWnd) PostMessageW(g_trayWnd, WM_STATUSCHG, 0, 0); g_statusDirty = true; }
static void sessionSend(Session& s, uint8_t type, const std::vector<uint8_t>& payload) {
    auto f = frame(type, payload);
    if (s.tcp != INVALID_SOCKET && !sendAll(s.tcp, f.data(), (int)f.size())) logf("send failed");
}
static void udpSend(Session& s, uint8_t type, const std::vector<uint8_t>& payload) {
    if (s.udp == INVALID_SOCKET) return;
    auto f = frame(type, payload); std::vector<uint8_t> d(4); memcpy(d.data(), &s.id, 4); d.insert(d.end(), f.begin(), f.end());
    send(s.udp, (const char*)d.data(), (int)d.size(), 0);
}
static void releaseHeld(Session& s) { for (auto& [t, a] : s.held) runAction(a, false); s.held.clear(); g_barrelHold = false; g_eraserHold = false; }
static void closeSession(Session& s, const char* why) {
    if (!s.active()) return;
    logf("session closed: %s (rtt %.2f ms; pen events %llu, retried %llu, failed %llu)", why, s.rtt, g_pen.injected, g_pen.retried, g_pen.failures);
    sessionSend(s, MSG_BYE, {});
    closesocket(s.tcp); s.tcp = INVALID_SOCKET;
    if (s.udp != INVALID_SOCKET) { closesocket(s.udp); s.udp = INVALID_SOCKET; }
    releaseHeld(s);
    g_pen.reset(); g_finger.reset();
    g_path = PATH_NONE;
    postStatus();
}
static std::vector<uint8_t> configPayload() {
    RECT r = target(); Writer w; w.put<uint16_t>((uint16_t)(r.right - r.left)); w.put<uint16_t>((uint16_t)(r.bottom - r.top)); return w.b;
}
// Settings the iPad needs to know (UI of the tablet surface). Text "key=value" lines.
static std::vector<uint8_t> settingsPayload() {
    Config c = cfg(); std::string t;
    auto kv = [&](const std::string& k, const std::string& v) { std::string vv = v; std::replace(vv.begin(), vv.end(), '\n', ' '); t += k + "=" + vv + "\n"; };
    kv("fingerMode", std::to_string(c.fingerMode));
    kv("trail", c.ipadTrail ? "1" : "0"); kv("aspect", c.ipadAspect ? "1" : "0"); kv("ghost", c.ipadGhost ? "1" : "0");
    kv("expressSide", std::to_string(c.expressSide)); kv("expressKeys", c.expressOn ? "1" : "0");
    kv("stream", c.stream ? "1" : "0");
    { char b[32]; snprintf(b, sizeof b, "%.3f", c.hoverSmooth); kv("hoverSmoothing", b); }
    kv("ghostContact", c.ghostContact ? "1" : "0");
    kv("express.count", std::to_string(c.express.size()));
    for (size_t i = 0; i < c.express.size(); i++) kv("express." + std::to_string(i) + ".label", c.express[i].label);
    std::vector<uint8_t> b(t.begin(), t.end()); return b;
}

static bool handshake(Session& s, SOCKET sock, bool usb, const std::string& ip) {
    s = Session(); s.tcp = sock; s.usb = usb; s.ip = ip;
    s.id = (uint32_t)(nowUs() ^ GetCurrentProcessId() ^ (uintptr_t)&s); if (!s.id) s.id = 1;
    uint16_t udpPort = 0;
    if (!usb) {
        s.udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in a{}; a.sin_family = AF_INET; bind(s.udp, (sockaddr*)&a, sizeof a);
        int al = sizeof a; getsockname(s.udp, (sockaddr*)&a, &al); udpPort = ntohs(a.sin_port);
        int rb = 1 << 20; setsockopt(s.udp, SOL_SOCKET, SO_RCVBUF, (const char*)&rb, sizeof rb);
        BOOL off = FALSE; DWORD br; WSAIoctl(s.udp, _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &off, sizeof off, nullptr, 0, &br, nullptr, nullptr);
    }
    auto fail = [&](const char* why) { logf("handshake: %s", why); closesocket(sock); if (s.udp != INVALID_SOCKET) closesocket(s.udp); s = Session(); return false; };
    wchar_t host[64]; DWORD hn = 64; GetComputerNameW(host, &hn);
    RECT r = target();
    Writer w; w.put(kMagic); w.put(kVersion); w.put(s.id); w.put(udpPort);
    w.put<uint16_t>((uint16_t)(r.right - r.left)); w.put<uint16_t>((uint16_t)(r.bottom - r.top));
    w.put<uint8_t>(usb ? 1 : 2); w.str(narrow(host));
    sessionSend(s, MSG_HELLO, w.b);
    uint8_t hdr[3];
    if (!recvAll(sock, hdr, 3, 3000)) return fail("no reply");
    uint16_t len = hdr[0] | (hdr[1] << 8);
    if (hdr[2] != MSG_HELLO_ACK || len < 1) return fail("bad reply");
    std::vector<uint8_t> pl(len - 1);
    if (!recvAll(sock, pl.data(), (int)pl.size(), 2000)) return fail("short reply");
    Reader rd(pl.data(), pl.size());
    uint32_t magic = rd.get<uint32_t>(); uint16_t ver = rd.get<uint16_t>(); uint16_t ipadUdp = rd.get<uint16_t>(); uint8_t caps = rd.get<uint8_t>();
    float vw = rd.get<float>(), vh = rd.get<float>(); std::string name = rd.str();
    if (magic != kMagic || ver != kVersion) return fail("magic/version mismatch");
    { std::lock_guard<std::mutex> l(g_peerMx); g_peerName = name; }
    if (!usb && s.udp != INVALID_SOCKET) {
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(ipadUdp); inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
        connect(s.udp, (sockaddr*)&a, sizeof a);
    }
    s.lastRx = nowUs();
    g_path = usb ? PATH_USB : PATH_TCP;
    if (!usb && cfg().lastHost != ip) { { std::lock_guard<std::mutex> l(g_cfgMx); g_cfg.lastHost = ip; } iniSet("lastHost", ip); }
    logf("session up: '%s' via %s (caps %u, view %.0fx%.0f)", name.c_str(), usb ? "USB" : ip.c_str(), caps, vw, vh);
    sessionSend(s, MSG_SETTINGS, settingsPayload());
    postStatus();
    return true;
}

static void onTrigger(Session& s, const std::string& name, bool down) {
    Config c = cfg(); std::string act;
    if (name.rfind("express.", 0) == 0) {
        size_t i = (size_t)atoi(name.c_str() + 8);
        if (i < c.express.size()) act = c.express[i].action;
    } else { auto it = c.actions.find(name); if (it != c.actions.end()) act = it->second; }
    hubBroadcast("trigger " + name + (down ? " down" : " up"));
    if (down) { if (s.held.count(name)) return; s.held[name] = act; runAction(act, true); }
    else { auto it = s.held.find(name); if (it == s.held.end()) return; runAction(it->second, false); s.held.erase(it); }
}

static void handleFrame(Session& s, uint8_t type, Reader& rd, bool viaUdp) {
    switch (type) {
    case MSG_PEN: {
        uint8_t n = rd.get<uint8_t>();
        for (int i = 0; i < n && rd.ok; i++) {
            PenSample p; p.seq = rd.get<uint32_t>(); p.t = rd.get<uint32_t>();
            p.x = rd.get<float>(); p.y = rd.get<float>(); p.pressure = rd.get<float>(); p.alt = rd.get<float>();
            p.az = rd.get<float>(); p.z = rd.get<float>(); p.roll = rd.get<float>(); p.flags = rd.get<uint8_t>();
            if (!rd.ok) break;
            if (s.haveSeq && (int32_t)(p.seq - s.lastSeq) <= 0) continue; // duplicate (UDP redundancy) or stale
            s.lastSeq = p.seq; s.haveSeq = true;
            g_pen.apply(p);
        }
        if (viaUdp) { s.lastUdpRx = nowUs(); if (g_path != PATH_UDP) { g_path = PATH_UDP; postStatus(); } }
        break;
    }
    case MSG_PING: {
        uint32_t id = rd.get<uint32_t>(); uint64_t t = rd.get<uint64_t>();
        Writer w; w.put(id); w.put(t); if (viaUdp) udpSend(s, MSG_PONG, w.b); else sessionSend(s, MSG_PONG, w.b);
        break;
    }
    case MSG_PONG: {
        rd.get<uint32_t>(); uint64_t t = rd.get<uint64_t>();
        float r = (nowUs() - t) / 1000.f; s.rtt = s.rtt == 0 ? r : s.rtt * 0.8f + r * 0.2f; g_rtt = s.rtt;
        if (viaUdp) { s.lastUdpRx = nowUs(); if (g_path == PATH_TCP) { g_path = PATH_UDP; logf("udp path up"); postStatus(); } }
        break;
    }
    case MSG_ACTION: { // v1 compatibility: 1 undo, 2 redo, 3 right click
        uint8_t a = rd.get<uint8_t>();
        const char* names[] = { "", "gesture.tap2", "gesture.tap3", "gesture.longPress" };
        if (a >= 1 && a <= 3) { onTrigger(s, names[a], true); onTrigger(s, names[a], false); }
        break;
    }
    case MSG_TRIGGER: {
        std::string name = rd.str(); uint8_t down = rd.get<uint8_t>();
        if (rd.ok) onTrigger(s, name, down != 0);
        break;
    }
    case MSG_GESTURE: {
        uint8_t kind = rd.get<uint8_t>(), phase = rd.get<uint8_t>();
        float a = rd.get<float>(), b = rd.get<float>(), cx = rd.get<float>(), cy = rd.get<float>();
        if (rd.ok && cfg().fingerMode == 1) g_finger.gesture(kind, phase, a, b, cx, cy);
        break;
    }
    case MSG_TOUCH: {
        uint8_t n = rd.get<uint8_t>(); std::vector<Contact> cs;
        for (int i = 0; i < n && rd.ok; i++) { Contact c; c.id = rd.get<uint8_t>(); c.phase = rd.get<uint8_t>(); c.x = rd.get<float>(); c.y = rd.get<float>(); if (rd.ok) cs.push_back(c); }
        int fm = cfg().fingerMode;
        if (fm == 2) g_finger.touchscreen(cs); else if (fm == 3) g_finger.trackpad(cs);
        break;
    }
    case MSG_BYE: closeSession(s, "peer said bye"); break;
    default: break;
    }
}

static void parseStream(Session& s) {
    size_t off = 0;
    while (s.rx.size() - off >= 3) {
        uint16_t len = s.rx[off] | (s.rx[off + 1] << 8);
        if (len < 1) { closeSession(s, "bad frame"); return; }
        if (s.rx.size() - off < 2u + len) break;
        Reader rd(s.rx.data() + off + 3, len - 1);
        handleFrame(s, s.rx[off + 2], rd, false);
        if (!s.active()) return;
        off += 2 + len;
    }
    s.rx.erase(s.rx.begin(), s.rx.begin() + off);
}

static VideoStreamer g_video;
static RECT videoTarget() { return target(); }

static void broadcastStatus(const Session& s) {
    std::string peer; { std::lock_guard<std::mutex> l(g_peerMx); peer = g_peerName; }
    char b[256];
    size_t blender; { std::lock_guard<std::mutex> l(g_hubMx); blender = g_blenderClients.size(); }
    snprintf(b, sizeof b, "status connected=%d path=%d rtt=%.2f eraser=%d usbsvc=%d usbdev=%d usbcable=%d blender=%zu ip=%s peer=", s.active() ? 1 : 0, g_path.load(),
             g_rtt.load(), (g_eraserToggle || g_eraserHold) ? 1 : 0, g_usbService ? 1 : 0, g_usbDeviceCount.load(), g_usbCableCount.load(), blender, s.active() ? s.ip.c_str() : "-");
    char st[96]; snprintf(st, sizeof st, " pen=%llu retry=%llu fail=%llu", g_pen.injected, g_pen.retried, g_pen.failures);
    std::string line(b); line.insert(line.find(" peer="), st);
    if (g_video.running()) {
        char v[96]; snprintf(v, sizeof v, " video=%dx%d vfps=%.0f vmbps=%.1f", g_video.width.load(), g_video.height.load(), g_video.fps.load(), g_video.mbps.load());
        line.insert(line.find(" peer="), v);
    }
    hubBroadcast(line + (s.active() ? peer : ""));
    std::string dev = "devices";
    { std::lock_guard<std::mutex> l(g_candMx); for (auto& c : g_cands) dev += " " + c.ip + "|" + c.name; }
    hubBroadcast(dev);
}

static void netThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Usbmux mux; Session s;
    uint64_t nextWifiTry = 0, nextBrowse = 0, lastHubStatus = 0;
    while (!g_quit) {
        Config c = cfg();
        if (c.useUsb) mux.ensure();
        uint64_t now = nowUs();
        // USB beats Wi-Fi: upgrade even while a Wi-Fi session is running
        if (c.useUsb && (!s.active() || !s.usb) && !mux.usbDevices.empty()) {
            SOCKET u = mux.connectDevice(kTcpPort);
            if (u != INVALID_SOCKET) { if (s.active()) closeSession(s, "switching to USB"); if (handshake(s, u, true, "usb")) s.usbId = mux.lastId; }
        }
        std::string forced; { std::lock_guard<std::mutex> l(g_cmdMx); forced.swap(g_connectIp); }
        if (!forced.empty()) { if (s.active()) closeSession(s, "user picked another iPad"); nextWifiTry = 0; }
        if (!s.active() && (c.useWifi || !forced.empty()) && (now >= nextWifiTry || !forced.empty())) {
            nextWifiTry = now + 2000000;
            if (c.useWifi && now >= nextBrowse) { nextBrowse = now + 8000000; startBrowse(); }
            std::vector<Candidate> cands; { std::lock_guard<std::mutex> l(g_candMx); cands = g_cands; }
            if (!c.lastHost.empty() && c.lastHost != c.host) cands.insert(cands.begin(), { c.lastHost, kTcpPort, "last", now });
            if (!c.host.empty()) cands.insert(cands.begin(), { c.host, kTcpPort, "manual", now });
            if (!forced.empty()) cands.insert(cands.begin(), { forced, kTcpPort, "picked", now });
            std::set<std::string> tried;
            for (auto& cand : cands) {
                if (!tried.insert(cand.ip).second) continue;
                SOCKET t = tcpConnect(cand.ip.c_str(), cand.port ? cand.port : kTcpPort, 800);
                if (t != INVALID_SOCKET && handshake(s, t, false, cand.ip)) break;
            }
        }

        fd_set r; FD_ZERO(&r);
        if (mux.listen != INVALID_SOCKET) FD_SET(mux.listen, &r);
        if (s.active()) { FD_SET(s.tcp, &r); if (s.udp != INVALID_SOCKET) FD_SET(s.udp, &r); }
        timeval tv{ 0, 20000 };
        int nsel = r.fd_count ? select(0, &r, nullptr, nullptr, &tv) : (Sleep(20), 0);
        now = nowUs();
        if (nsel > 0) {
            if (mux.listen != INVALID_SOCKET && FD_ISSET(mux.listen, &r)) mux.onReadable();
            if (s.active() && FD_ISSET(s.tcp, &r)) {
                uint8_t tmp[16384]; int k = recv(s.tcp, (char*)tmp, sizeof tmp, 0);
                if (k <= 0) closeSession(s, "tcp closed");
                else { s.rx.insert(s.rx.end(), tmp, tmp + k); s.lastRx = now; parseStream(s); }
            }
            if (s.active() && s.udp != INVALID_SOCKET && FD_ISSET(s.udp, &r)) {
                uint8_t d[2048];
                for (;;) {
                    u_long avail = 0; ioctlsocket(s.udp, FIONREAD, &avail);
                    int k = recv(s.udp, (char*)d, sizeof d, 0);
                    if (k >= 4) {
                        uint32_t sid; memcpy(&sid, d, 4);
                        if (sid == s.id) {
                            s.lastRx = now; size_t off = 4;
                            while (off + 3 <= (size_t)k) {
                                uint16_t len = d[off] | (d[off + 1] << 8); if (len < 1 || off + 2 + len > (size_t)k) break;
                                Reader rd(d + off + 3, len - 1); handleFrame(s, d[off + 2], rd, true); off += 2 + len;
                                if (!s.active()) break;
                            }
                        }
                    }
                    if (!s.active() || avail <= (u_long)std::max(k, 0)) break; // drain queued datagrams in one go
                }
            }
        }
        if (s.active()) {
            if ((int64_t)(now - s.lastPing) > (s.usb ? 500000 : 250000)) {
                s.lastPing = now; Writer w; w.put(++s.pingId); w.put<uint64_t>(now);
                if (s.udp != INVALID_SOCKET) udpSend(s, MSG_PING, w.b); // also opens/keeps the UDP path
                else sessionSend(s, MSG_PING, w.b);
                if (s.udp != INVALID_SOCKET && (s.pingId % 4) == 0) sessionSend(s, MSG_PING, w.b); // RTT even if UDP is blocked
            }
            if (g_targetChanged.exchange(false)) sessionSend(s, MSG_CONFIG, configPayload());
            if (g_settingsDirty.exchange(false)) sessionSend(s, MSG_SETTINGS, settingsPayload());
            if ((int64_t)(now - s.lastStatus) > 1000000 || g_statusDirty) {
                s.lastStatus = now; Writer w; w.put<float>(s.rtt); w.put<uint8_t>((uint8_t)g_path.load()); w.put<uint8_t>((uint8_t)cfg().hoverMode);
                w.put<uint8_t>((g_eraserToggle || g_eraserHold) ? 1 : 0);
                sessionSend(s, MSG_STATUS, w.b);
                if (g_trayWnd) PostMessageW(g_trayWnd, WM_STATUSCHG, 0, 0);
            }
            if (!s.usb && g_path == PATH_UDP && (int64_t)(now - s.lastUdpRx) > 1500000) { g_path = PATH_TCP; logf("udp path stale, using tcp"); postStatus(); }
            if ((int64_t)(now - s.lastRx) > 3000000) closeSession(s, "timeout");
        }
        // screen streaming: its own thread and TCP connection, started and stopped with the session
        {
            static std::string videoKey; static uint64_t nextVideo = 0;
            bool want = s.active() && c.stream && (s.usb || !c.streamUsbOnly);
            char key[96]; snprintf(key, sizeof key, "%u/%d/%d/%d", s.id, s.usb ? s.usbId : -1, c.streamFps, c.streamKbps);
            if (want && (!g_video.running() || videoKey != key) && (int64_t)(now - nextVideo) >= 0) {
                nextVideo = now + 2000000; videoKey = key;
                bool usb = s.usb; int dev = s.usbId; std::string ip = s.ip;
                StreamOptions o; o.fps = c.streamFps; o.kbps = c.streamKbps;
                logf("video: starting (%s)", usb ? "USB" : ip.c_str());
                g_video.start([usb, dev, ip]() { return usb ? muxConnectPort(dev, kVideoPort) : tcpConnect(ip.c_str(), kVideoPort, 1500); },
                              o, StreamHooks{ videoTarget, logf });
            } else if (!want && g_video.running()) {
                logf("video: stopping"); g_video.stop(); videoKey.clear();
            }
        }
        if (g_statusDirty.exchange(false) || (int64_t)(now - lastHubStatus) > 1000000) { lastHubStatus = now; broadcastStatus(s); }
    }
    g_video.stop();
    closeSession(s, "quit");
}

// ================================================================ hub server thread
static void reloadAll() {
    loadConfig(); buildCurve(); updateTarget();
    g_settingsDirty = true; g_ghostStyleDirty = true; g_statusDirty = true;
    logf("settings reloaded");
}
static void hubThread() {
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(kHubPort); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL excl = TRUE; setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof excl);
    if (bind(ls, (sockaddr*)&a, sizeof a) != 0 || listen(ls, 8) != 0) { logf("hub: port %u busy, settings app / Blender Link unavailable", kHubPort); closesocket(ls); return; }
    std::map<SOCKET, std::string> inbuf;
    while (!g_quit) {
        fd_set r; FD_ZERO(&r); FD_SET(ls, &r);
        { std::lock_guard<std::mutex> lk(g_hubMx); for (SOCKET c : g_hubClients) FD_SET(c, &r); }
        timeval tv{ 0, 100000 };
        if (select(0, &r, nullptr, nullptr, &tv) <= 0) continue;
        if (FD_ISSET(ls, &r)) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c != INVALID_SOCKET) {
                u_long nb = 1; ioctlsocket(c, FIONBIO, &nb); setNoDelay(c);
                int sb = 256 * 1024; setsockopt(c, SOL_SOCKET, SO_SNDBUF, (const char*)&sb, sizeof sb);
                { std::lock_guard<std::mutex> lk(g_hubMx); g_hubClients.push_back(c); }
                g_statusDirty = true;
            }
        }
        std::vector<SOCKET> clients; { std::lock_guard<std::mutex> lk(g_hubMx); clients = g_hubClients; }
        for (SOCKET c : clients) {
            if (!FD_ISSET(c, &r)) continue;
            char tmp[4096]; int k = recv(c, tmp, sizeof tmp, 0);
            if (k <= 0) {
                if (k == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
                    std::lock_guard<std::mutex> lk(g_hubMx);
                    g_hubClients.erase(std::remove(g_hubClients.begin(), g_hubClients.end(), c), g_hubClients.end()); closesocket(c); inbuf.erase(c);
                    hubDropBlender(c); g_statusDirty = true;
                }
                continue;
            }
            std::string& b = inbuf[c]; b.append(tmp, k);
            size_t nl;
            while ((nl = b.find('\n')) != std::string::npos) {
                std::string line = b.substr(0, nl); b.erase(0, nl + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line == "reload") { if (g_msgWnd) PostMessageW(g_msgWnd, WM_RELOAD, 0, 0); else reloadAll(); }
                else if (line == "quit") { g_quit = true; if (g_msgWnd) PostMessageW(g_msgWnd, WM_CLOSE, 0, 0); }
                else if (line == "eraser") { g_eraserToggle = !g_eraserToggle; g_statusDirty = true; }
                else if (line.rfind("connect ", 0) == 0) { std::lock_guard<std::mutex> l(g_cmdMx); g_connectIp = line.substr(8); }
                else if (line == "status") g_statusDirty = true;
                else if (line.rfind("blender ", 0) == 0) { // "blender <pid> cursor=<0|1>"
                    unsigned pid = 0; int on = 0;
                    if (sscanf_s(line.c_str(), "blender %u cursor=%d", &pid, &on) == 2) {
                        { std::lock_guard<std::mutex> lk(g_hubMx);
                          if (on && pid) g_blenderCursorPids[c] = pid; else g_blenderCursorPids.erase(c);
                          g_blenderCursorCount = (int)g_blenderCursorPids.size(); }
                        logf("Blender Link: %s (process %u)", on ? "Blender's own brush cursor follows the Pencil" : "Pero draws the hover circle", pid);
                    }
                }
                else if (line == "hello blender") { { std::lock_guard<std::mutex> lk(g_hubMx); g_blenderClients.insert(c); } g_statusDirty = true; logf("Blender Link connected"); }
            }
        }
    }
    closesocket(ls);
}

// ================================================================ standalone tray (when not driven by the settings app)
static NOTIFYICONDATAW g_nid{};
static HICON g_icons[4];
static HICON makeIcon(COLORREF col) {
    const int S = 32; BITMAPV5HEADER bh{}; bh.bV5Size = sizeof bh; bh.bV5Width = S; bh.bV5Height = -S; bh.bV5Planes = 1;
    bh.bV5BitCount = 32; bh.bV5Compression = BI_BITFIELDS; bh.bV5RedMask = 0xFF0000; bh.bV5GreenMask = 0xFF00; bh.bV5BlueMask = 0xFF; bh.bV5AlphaMask = 0xFF000000;
    HDC dc = GetDC(nullptr); uint32_t* px; HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bh, DIB_RGB_COLORS, (void**)&px, nullptr, 0); ReleaseDC(nullptr, dc);
    float R = GetRValue(col) / 255.f, G = GetGValue(col) / 255.f, B = GetBValue(col) / 255.f;
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float fx = x + 0.5f, fy = y + 0.5f;
        float t = std::max(0.f, std::min(1.f, ((fx - 6) * 20 + (fy - 26) * -20) / (20.f * 20 * 2)));
        float lx = 6 + 20 * t, ly = 26 - 20 * t; float d = sqrtf((fx - lx) * (fx - lx) + (fy - ly) * (fy - ly));
        float w = 2.5f + 2.5f * t;
        float a = std::max(0.f, std::min(1.f, w - d + 0.5f));
        float dd = sqrtf((fx - 5) * (fx - 5) + (fy - 27) * (fy - 27)); a = std::max(a, std::max(0.f, std::min(1.f, 3.2f - dd)));
        uint8_t A = (uint8_t)(a * 255);
        px[y * S + x] = (A << 24) | ((uint8_t)(R * A) << 16) | ((uint8_t)(G * A) << 8) | (uint8_t)(B * A);
    }
    HBITMAP mask = CreateBitmap(S, S, 1, 1, nullptr);
    ICONINFO ii{ TRUE, 0, 0, mask, color }; HICON ic = CreateIconIndirect(&ii);
    DeleteObject(mask); DeleteObject(color); return ic;
}
static void updateTray() {
    if (!g_trayWnd) return;
    int p = g_path; std::string peer; { std::lock_guard<std::mutex> l(g_peerMx); peer = g_peerName; }
    g_nid.hIcon = g_icons[p];
    std::wstring tip = L"Pero — ";
    if (p == PATH_NONE) tip += L"waiting for iPad";
    else { wchar_t b[96]; swprintf(b, 96, L"%s · %s · %.1f ms", widen(peer).c_str(), p == PATH_USB ? L"USB" : p == PATH_UDP ? L"Wi-Fi" : L"Wi-Fi TCP", g_rtt.load()); tip += b; }
    wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    g_nid.uFlags = NIF_ICON | NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}
enum { ID_EXIT = 100, ID_HOVER_GHOST, ID_HOVER_PEN, ID_SETTINGS, ID_MON_BASE = 300 };
static void showMenu(HWND w) {
    Config c = cfg(); HMENU m = CreatePopupMenu(), mons = CreatePopupMenu();
    auto mlist = enumMonitors();
    for (size_t i = 0; i < mlist.size(); i++) {
        wchar_t b[128]; RECT r = mlist[i].r;
        swprintf(b, 128, L"Monitor %zu  (%ldx%ld)%s", i + 1, r.right - r.left, r.bottom - r.top, mlist[i].primary ? L"  primary" : L"");
        AppendMenuW(mons, MF_STRING | (c.monitor == (int)i ? MF_CHECKED : 0), ID_MON_BASE + 1 + i, b);
    }
    AppendMenuW(mons, MF_STRING | (c.monitor == -1 ? MF_CHECKED : 0), ID_MON_BASE, L"All monitors");
    std::wstring settingsExe = g_exeDir + L"\\Pero.exe";
    if (GetFileAttributesW(settingsExe.c_str()) != INVALID_FILE_ATTRIBUTES) AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Open Pero settings…");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)mons, L"Map to");
    AppendMenuW(m, MF_STRING | (c.hoverMode == 0 ? MF_CHECKED : 0), ID_HOVER_GHOST, L"Hover: ghost only (cursor stays put)");
    AppendMenuW(m, MF_STRING | (c.hoverMode == 1 ? MF_CHECKED : 0), ID_HOVER_PEN, L"Hover: real pen hover");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    POINT pt; GetCursorPos(&pt); SetForegroundWindow(w);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, nullptr);
    DestroyMenu(m);
}
static LRESULT CALLBACK msgProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (m == WM_TRAY && (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP)) { showMenu(w); return 0; }
    if (m == WM_STATUSCHG) { updateTray(); return 0; }
    if (m == WM_RELOAD) { reloadAll(); return 0; }
    if (m == taskbarCreated && g_trayWnd) { Shell_NotifyIconW(NIM_ADD, &g_nid); return 0; }
    if (m == WM_DISPLAYCHANGE) { updateTarget(); return 0; }
    if (m == WM_COMMAND) {
        int id = LOWORD(wp);
        if (id == ID_HOVER_GHOST) iniSet("hoverMode", "0");
        else if (id == ID_HOVER_PEN) iniSet("hoverMode", "1");
        else if (id >= ID_MON_BASE && id < ID_MON_BASE + 32) iniSet("monitor", std::to_string(id - ID_MON_BASE - 1));
        else if (id == ID_SETTINGS) { ShellExecuteW(nullptr, L"open", (g_exeDir + L"\\Pero.exe").c_str(), nullptr, g_exeDir.c_str(), SW_SHOWNORMAL); return 0; }
        else if (id == ID_EXIT) { DestroyWindow(w); return 0; }
        reloadAll();
        return 0;
    }
    if (m == WM_DESTROY) { if (g_trayWnd) Shell_NotifyIconW(NIM_DELETE, &g_nid); PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}

// ================================================================ entry
// Headless checks of the pure logic (used by CI): pero-host.exe --selftest, exit code = failures.
static int selfTest() {
    int fails = 0;
    auto check = [&](bool ok, const char* what) { logf("%s %s", ok ? "PASS" : "FAIL", what); if (!ok) fails++; };
    check(parseKeys("ctrl+z").size() == 2, "keys ctrl+z");
    check(parseKeys("ctrl+shift+z").size() == 3, "keys ctrl+shift+z");
    check(parseKeys("space").size() == 1 && parseKeys("space")[0] == VK_SPACE, "keys space");
    check(parseKeys("[").size() == 1, "keys [");
    check(parseKeys("ctrl++").size() == 2, "keys ctrl++");
    check(parseKeys("f5").size() == 1 && parseKeys("f5")[0] == VK_F5, "keys f5");
    { std::lock_guard<std::mutex> l(g_cfgMx); g_cfg = Config(); } buildCurve();
    check(fabsf(mapPressure(0.5f) - 0.5f) < 0.01f, "linear curve");
    { std::lock_guard<std::mutex> l(g_cfgMx); g_cfg.c1x = 0.1f; g_cfg.c1y = 0.6f; g_cfg.c2x = 0.4f; g_cfg.c2y = 0.9f; } buildCurve();
    check(mapPressure(0.3f) > 0.5f, "soft curve boosts light pressure");
    { std::lock_guard<std::mutex> l(g_cfgMx); g_cfg = Config(); g_cfg.pMin = 0.2f; g_cfg.pMax = 0.8f; g_cfg.pThreshold = 0.1f; } buildCurve();
    check(fabsf(mapPressure(0.05f) - 0.2f) < 0.01f && fabsf(mapPressure(1) - 0.8f) < 0.01f, "min/max/threshold");
    { // hover filter at the default strength: steady at rest, keeps up when moving
        const float cut = 9.f * powf(0.04f, 0.5f);
        OneEuro f; float mn = 1e9f, mx = -1e9f; uint32_t seed = 1;
        for (int i = 0; i < 720; i++) {
            seed = seed * 1664525u + 1013904223u;
            float o = f.step(100 + ((int)((seed >> 8) % 2001) - 1000) / 1000.f * 3, 1.f / 240, cut, 0.02f); // +-3 px noise
            if (i > 240) { mn = std::min(mn, o); mx = std::max(mx, o); }
        }
        logf("hover filter: +-3 px noise at rest -> %.2f px spread", mx - mn);
        check(mx - mn < 1.5f, "hover filter calms a resting Pencil");
        OneEuro g; float o = 0;
        for (int i = 0; i < 240; i++) o = g.step(i * 10.f, 1.f / 240, cut, 0.02f);                           // 2400 px/s
        logf("hover filter: lag at 2400 px/s = %.1f px (%.1f ms)", 2390 - o, (2390 - o) / 2.4f);
        check(2390 - o < 36, "hover filter lags under 15 ms at speed");
    }
    { // tilt stabilizer: a 3-sample glitch (finger near the tip) must not reach the app; a real turn must
        Config c; PenInjector inj; float worst = 0;
        auto tiltOf = [](const PenSample& s) { return std::pair<float, float>(cosf(s.alt) * cosf(s.az), cosf(s.alt) * sinf(s.az)); };
        for (int i = 0; i < 240; i++) {
            PenSample s{}; s.t = (uint32_t)(i * 4167); s.flags = F_CONTACT | F_RANGE | F_TILT; s.alt = 0.9f; s.az = 0.5f;
            if (i >= 100 && i < 103) { s.alt = 0.4f; s.az = 2.6f; }                 // glitch: ~70 degrees off for 12 ms
            inj.steadyTilt(c, s);
            auto [x, y] = tiltOf(s); float gx = cosf(0.9f) * cosf(0.5f), gy = cosf(0.9f) * sinf(0.5f);
            worst = std::max(worst, sqrtf((x - gx) * (x - gx) + (y - gy) * (y - gy)));
        }
        logf("tilt stabilizer: 70 deg glitch for 3 samples -> %.1f deg reaches the app (%u jumps counted)", asinf(std::min(1.f, worst)) * 57.29578f, inj.stroke.jumps);
        check(worst < 0.12f && inj.stroke.jumps >= 1, "tilt stabilizer hides a short glitch");
        PenInjector inj2; PenSample s{};
        for (int i = 0; i < 120; i++) { // real turn: upright to 60 degrees over 0.25 s, then hold
            s = PenSample{}; s.t = (uint32_t)(i * 4167); s.flags = F_CONTACT | F_RANGE | F_TILT; s.az = 1.f;
            s.alt = 1.5708f - 1.047f * std::min(1.f, i / 60.f); float want = s.alt;
            inj2.steadyTilt(c, s);
            if (i == 119) { logf("tilt stabilizer: after a real 60 deg turn the error is %.1f deg", fabsf(s.alt - want) * 57.29578f); check(fabsf(s.alt - want) < 0.03f, "tilt stabilizer follows a real turn"); }
        }
        check(inj2.stroke.jumps == 0, "a real turn is not counted as a glitch");
    }
    logf("selftest: %d failure(s)", fails);
    return fails;
}

static std::wstring argValue(const std::wstring& args, const std::wstring& key) {
    size_t p = args.find(key); if (p == std::wstring::npos) return {};
    p += key.size(); bool q = p < args.size() && args[p] == L'"'; if (q) p++;
    size_t e = q ? args.find(L'"', p) : args.find(L' ', p); if (e == std::wstring::npos) e = args.size();
    return args.substr(p, e - p);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
    QueryPerformanceFrequency(&g_qpf);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH); g_exeDir = exe; g_exeDir = g_exeDir.substr(0, g_exeDir.find_last_of(L'\\'));
    std::wstring args = cmd ? cmd : L"";
    g_dry = args.find(L"--dry") != std::wstring::npos;
    g_nogui = args.find(L"--nogui") != std::wstring::npos;
    g_engine = args.find(L"--engine") != std::wstring::npos;
    int exitAfter = _wtoi(argValue(args, L"--exit-after=").c_str());
    DWORD parentPid = (DWORD)_wtoi(argValue(args, L"--parent=").c_str());
    g_cfgDir = argValue(args, L"--config=");
    if (g_cfgDir.empty()) g_cfgDir = g_exeDir;
    SHCreateDirectoryExW(nullptr, g_cfgDir.c_str(), nullptr);
    g_log = _wfsopen((g_cfgDir + L"\\pero-engine.log").c_str(), L"w", _SH_DENYWR);

    if (args.find(L"--selftest") != std::wstring::npos) return selfTest();
    if (args.find(L"--ghost-shot=") != std::wstring::npos) { loadConfig(); return ghostShot(argValue(args, L"--ghost-shot=")); }
    HANDLE single = CreateMutexW(nullptr, TRUE, g_dry ? L"PeroHostDry" : L"PeroHostSingleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { logf("already running"); return 0; }

    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // migrate the v1 file name
    if (GetFileAttributesW(iniPath().c_str()) == INVALID_FILE_ATTRIBUTES) MoveFileW((g_cfgDir + L"\\pero-host.ini").c_str(), iniPath().c_str());
    loadConfig(); buildCurve(); updateTarget();
    if (!g_pen.init() && !g_engine) MessageBoxW(nullptr, L"Could not create a synthetic pen device (needs Windows 10 1809 or newer).", L"Pero", MB_ICONERROR);
    timeBeginPeriod(1);
    logf("pero engine started%s%s%s", g_engine ? " (engine mode)" : "", g_dry ? " (dry run)" : "", g_nogui ? " (no gui)" : "");

    if (!g_nogui) {
        WNDCLASSW wc{}; wc.hInstance = inst;
        wc.lpfnWndProc = ghostProc; wc.lpszClassName = L"PeroGhost"; RegisterClassW(&wc);
        g_ghostWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                     L"PeroGhost", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, inst, nullptr);
        g_ghostTimer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!g_ghostTimer) g_ghostTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr); // before Windows 10 1803
        SetWindowDisplayAffinity(g_ghostWnd, WDA_EXCLUDEFROMCAPTURE); // keep the ghost out of the stream to the iPad (and screenshots)
        // standalone: class "PeroTray" (installer looks for it to stop us); engine: hidden "PeroEngine"
        wc.lpfnWndProc = msgProc; wc.lpszClassName = g_engine ? L"PeroEngine" : L"PeroTray"; RegisterClassW(&wc);
        g_msgWnd = CreateWindowExW(0, wc.lpszClassName, L"Pero", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
        if (!g_engine) {
            g_trayWnd = g_msgWnd;
            g_icons[PATH_NONE] = makeIcon(RGB(150, 150, 150)); g_icons[PATH_USB] = makeIcon(RGB(80, 220, 120));
            g_icons[PATH_UDP] = makeIcon(RGB(90, 170, 255)); g_icons[PATH_TCP] = makeIcon(RGB(255, 190, 70));
            g_nid.cbSize = sizeof g_nid; g_nid.hWnd = g_trayWnd; g_nid.uID = 1; g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
            g_nid.uCallbackMessage = WM_TRAY; g_nid.hIcon = g_icons[0]; wcscpy_s(g_nid.szTip, L"Pero — waiting for iPad");
            Shell_NotifyIconW(NIM_ADD, &g_nid);
        }
    }
    std::thread hub(hubThread);
    std::thread net(netThread);
    auto requestQuit = [] { g_quit = true; if (g_msgWnd) PostMessageW(g_msgWnd, WM_CLOSE, 0, 0); };
    if (exitAfter > 0) std::thread([exitAfter, requestQuit] { Sleep(exitAfter * 1000); requestQuit(); }).detach();
    if (parentPid) { // engine dies with the settings app
        HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
        if (parent) std::thread([parent, requestQuit] { WaitForSingleObject(parent, INFINITE); requestQuit(); }).detach();
    }
    if (!g_nogui) {
        // messages + the ghost's refresh-rate tick (a waitable timer is far finer than WM_TIMER's ~16 ms)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        for (bool run = true; run;) {
            DWORD r = MsgWaitForMultipleObjects(1, &g_ghostTimer, FALSE, INFINITE, QS_ALLINPUT);
            if (r == WAIT_OBJECT_0) ghostFrame(g_ghostWnd);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { run = false; break; }
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
        }
    }
    else { while (!g_quit) Sleep(50); }
    g_quit = true; net.join(); hub.join();
    if (g_browsing) DnsServiceBrowseCancel(&g_browseCancel);
    if (g_pen.dev) DestroySyntheticPointerDevice(g_pen.dev);
    if (g_finger.touchDev) DestroySyntheticPointerDevice(g_finger.touchDev);
    logf("exit (injected %llu pen events, %llu recovered by retry, %llu failures)", g_pen.injected, g_pen.retried, g_pen.failures);
    timeEndPeriod(1);
    ReleaseMutex(single);
    return 0;
}
