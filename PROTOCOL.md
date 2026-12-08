# Pero wire protocol (v1)

Two links exist:

* **iPad ↔ PC** (binary, below): the iPad app is the server, the Windows engine (`pero-host.exe`) is the client.
* **Local hub** (text, at the end): the engine talks to the Pero settings app and the Blender add-on on `127.0.0.1:47830`.

## iPad ↔ PC

All integers little-endian, floats IEEE-754 f32. Strings are `u8 n, n bytes UTF-8`.

| Port  | Proto | What |
|-------|-------|------|
| 47810 | TCP   | control + pen (USB via usbmux, or Wi-Fi). Bonjour `_pero._tcp` |
| 47811 | UDP   | low-latency pen path on Wi-Fi |
| 47812 | TCP   | screen stream PC→iPad (separate connection so video never delays pen data), see "Video" |

Frame: `u16 len` (type + payload bytes), `u8 type`, payload.
UDP datagram: `u32 session` followed by one or more frames.

| Type | Name      | Dir      | Payload |
|------|-----------|----------|---------|
| 1    | HELLO     | PC→iPad  | u32 magic 'PERO', u16 ver, u32 session, u16 pcUdpPort, u16 w, u16 h, u8 transport (1 USB, 2 Wi-Fi), str name |
| 2    | HELLO_ACK | iPad→PC  | u32 magic, u16 ver, u16 ipadUdpPort, u8 caps (1 hover, 2 roll), f32 viewW, f32 viewH, str name |
| 3    | PEN       | iPad→PC  | u8 count, count × sample (37 bytes) |
| 4    | PING      | both     | u32 id, u64 senderTimeUs |
| 5    | PONG      | both     | echo of PING |
| 6    | ACTION    | iPad→PC  | u8 action (1 undo, 2 redo, 3 right click). Legacy, superseded by TRIGGER |
| 7    | STATUS    | PC→iPad  | f32 rttMs, u8 path (1 USB, 2 Wi-Fi UDP, 3 Wi-Fi TCP), u8 hoverMode (0 ghost, 1 pen, 2 off), u8 eraser (1 = eraser mode on) |
| 8    | CONFIG    | PC→iPad  | u16 w, u16 h (aspect of the mapped screen area) |
| 9    | BYE       | both     | — |
| 10   | SETTINGS  | PC→iPad  | UTF-8 text, `key=value` lines (see below) |
| 11   | TRIGGER   | iPad→PC  | str name, u8 down (1 pressed, 0 released) |
| 12   | GESTURE   | iPad→PC  | u8 kind (1 pinch, 2 two-finger pan), u8 phase (0 began, 1 changed, 2 ended), f32 a, f32 b, f32 cx, f32 cy |
| 13   | TOUCH     | iPad→PC  | u8 n, n × (u8 id, u8 phase (0 began, 1 moved, 2 ended, 3 cancelled), f32 x, f32 y) |

### Pen samples

Sample: `u32 seq, u32 tUs, f32 x, f32 y, f32 pressure(0..1), f32 altitude(rad), f32 azimuth(rad, view coords, y down), f32 z(hover 0..1), f32 roll(rad), u8 flags`.
x/y are normalized to the active area (0..1). Flags: 1 contact, 2 in range (hover), 4 eraser, 8 barrel, 16 has tilt, 32 has roll, 64 tilt is an iPadOS estimate that will not be corrected (diagnostic only), 128 a finger or palm is on the glass.

`seq` grows monotonically across the iPad app lifetime. The PC applies only samples with seq > last applied.
On UDP every datagram carries the last up-to-8 samples (redundancy), and the iPad repeats it at 30 Hz
when idle so a lost "pen up" is recovered and the Wi-Fi radio stays awake.

### Triggers

TRIGGER names are mapped to actions on the PC (`action.<name>` in `pero.ini`, express keys use `express.<i>.action`):

| Name | Source |
|------|--------|
| `pencil.doubleTap` | Apple Pencil 2 / Pro double-tap (sent as down + up) |
| `pencil.squeeze`   | Apple Pencil Pro squeeze (down while squeezed) |
| `gesture.tap2` / `tap3` / `tap4` | two/three/four-finger tap |
| `gesture.longPress` | one-finger long press (down while held) |
| `express.<i>` | on-screen express key `i` (down while held) |

### Gestures and touch

Sent only in finger mode 1 (gestures). Pinch: `a` = scale factor since the previous event, `cx, cy` = centre
(normalized). Pan: `a, b` = delta in normalized active-area units.

TOUCH is sent in finger modes 2 (touchscreen) and 3 (trackpad): every frame lists all current contacts.

### SETTINGS keys

`fingerMode` (0 off, 1 gestures, 2 touchscreen, 3 trackpad), `trail`, `aspect`, `ghost` (0/1: iPad-side drawing aids),
`expressSide` (0 left, 1 right), `expressKeys` (0/1), `express.count`, `express.<i>.label`, `stream` (0/1: the PC streams its screen).
Sent after HELLO_ACK and whenever the settings change. The PC owns all configuration.

## Video (TCP 47812)

The PC connects to the iPad (over usbmux on USB, directly on Wi-Fi) once a session is up and streaming is on.
Framing: `u32 len` (type + payload bytes), `u8 type`, payload. Little-endian.

| Type | Name    | Dir     | Payload |
|------|---------|---------|---------|
| 1    | HELLO   | iPad→PC | u16 maxW, u16 maxH (device pixels of the drawing area), u8 maxFps. Sent on connect and again when the area changes |
| 3    | FRAME   | PC→iPad | u8 flags (1 = IDR), u64 captureTimeUs (PC clock), H.264 Annex-B access unit (SPS/PPS precede every IDR) |
| 4    | KEYREQ  | iPad→PC | — (decoder needs an IDR) |
| 5    | INFO    | PC→iPad | u16 w, u16 h, u8 fps of the stream that follows |

The PC captures the mapped area (DXGI Desktop Duplication), scales it to fit `maxW × maxH` without upscaling, converts
to NV12 BT.709 limited range on the GPU and encodes H.264 High with a hardware MFT in low-latency mode (no B-frames,
IDR every 4 s and on request). Frames are only sent when the screen changes, so a static screen sends nothing.
The pen ghost is excluded from capture (`WDA_EXCLUDEFROMCAPTURE`).

## Local hub (127.0.0.1:47830)

Plain text, one message per `\n`-terminated line. Any number of clients may connect.

Client → engine:

| Line | Effect |
|------|--------|
| `reload` | re-read `pero.ini` (the app sends this after each change) |
| `quit` | stop the engine |
| `eraser` | toggle eraser mode |
| `connect <ip>` | connect to this iPad now (Wi-Fi) |
| `status` | request a `status` line now |
| `hello blender` | register as a Blender Link client (counted in `status blender=`) |
| `blender <pid> cursor=<0\|1>` | 1: while the Pencil hovers over a window of process `pid`, the engine hovers as a real pen even in ghost mode and hides the ghost, so the app's own brush cursor follows. Forgotten when the client disconnects |

Engine → clients:

| Line | Meaning |
|------|---------|
| `status connected=0/1 path=N rtt=ms eraser=0/1 usbsvc=0/1 usbdev=N usbcable=N blender=N ip=... pen=N retry=N fail=N [video=WxH vfps=N vmbps=N] peer=<name>` | about once a second and on change. `peer` is last and may contain spaces. `usbcable` counts iPads Windows sees on USB even without Apple's service |
| `devices ip\|name ...` | iPads found over Bonjour |
| `pen sx sy raw out z contact inrange eraser tiltX tiltY nx ny src` | live pen, at most every 4 ms. `sx sy` screen px (virtual desktop), `raw` iPad pressure, `out` pressure after the curve, `nx ny` normalized 0..1, `src` bits: 1 tilt is an iPadOS estimate, 2 a hand is on the glass (clients must accept lines without it) |
| `trigger <name> down\|up` | an iPad trigger fired |
| `op <operator>` | a `blender:` action fired. The Blender add-on runs it as `bpy.ops.<operator>()` |
| `log <text>` | engine log line |
