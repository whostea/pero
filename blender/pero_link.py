bl_info = {
    "name": "Pero Link",
    "author": "Pero contributors",
    "version": (1, 0, 0),
    "blender": (3, 6, 0),
    "location": "3D View > Sidebar (N) > Pero",
    "description": "Live link to Pero (iPad + Apple Pencil tablet): brush circle follows the hovering Pencil, "
                   "live pressure/tilt, express keys can run Blender operators",
    "category": "Interface",
    "doc_url": "https://github.com/whostea/pero",
}

# Pero's engine runs a local line protocol on 127.0.0.1:47830 (see PROTOCOL.md, "Local hub").
# We only read pen state and "op" commands; pressure itself still reaches Blender through Windows Ink.

import bpy
import gpu
import math
import os
import queue
import socket
import sys
import threading
import time
from gpu_extras.batch import batch_for_shader

HUB = ("127.0.0.1", 47830)

state = {
    "connected": False, "peer": "", "path": 0,
    "sx": 0, "sy": 0, "raw": 0.0, "out": 0.0, "z": 0.0,
    "contact": False, "inrange": False, "eraser": False, "tx": 0, "ty": 0,
    "stamp": 0.0, "dirty": False,
}
ops = queue.Queue()
_stop = threading.Event()
_thread = None
_draw_handle = None


# ---------------------------------------------------------------- network thread

def _reader():
    while not _stop.is_set():
        try:
            s = socket.create_connection(HUB, timeout=1.0)
        except OSError:
            state["connected"] = False
            _stop.wait(1.0)
            continue
        try:
            s.sendall(b"hello blender\n")
            s.settimeout(0.5)
            buf = b""
            while not _stop.is_set():
                try:
                    d = s.recv(65536)
                except socket.timeout:
                    continue
                if not d:
                    break
                buf += d
                *lines, buf = buf.split(b"\n")
                for raw in lines:
                    _handle(raw.decode("utf-8", "replace"))
        except OSError:
            pass
        finally:
            try:
                s.close()
            except OSError:
                pass
        state["connected"] = False
        state["inrange"] = False
        state["dirty"] = True
        _stop.wait(0.5)


def _handle(line):
    kind, _, rest = line.partition(" ")
    if kind == "pen":
        p = rest.split(" ")
        if len(p) < 12:
            return
        state.update(sx=int(p[0]), sy=int(p[1]), raw=float(p[2]), out=float(p[3]), z=float(p[4]),
                     contact=p[5] == "1", inrange=p[6] == "1", eraser=p[7] == "1",
                     tx=int(p[8]), ty=int(p[9]), stamp=time.monotonic(), dirty=True)
    elif kind == "status":
        peer = ""
        if "peer=" in rest:
            rest, peer = rest.split("peer=", 1)
        kv = dict(x.split("=", 1) for x in rest.split() if "=" in x)
        state["connected"] = kv.get("connected") == "1"
        state["path"] = int(kv.get("path", "0") or 0)
        state["peer"] = peer.strip()
    elif kind == "op":
        ops.put(rest.strip())


# ---------------------------------------------------------------- screen -> Blender window coordinates (Windows)

if sys.platform == "win32":
    import ctypes
    from ctypes import wintypes
    _user32 = ctypes.windll.user32

    def _blender_hwnds():
        pid = os.getpid()
        found = []
        cls = ctypes.create_unicode_buffer(64)

        @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        def cb(h, _):
            p = wintypes.DWORD()
            _user32.GetWindowThreadProcessId(h, ctypes.byref(p))
            if p.value == pid and _user32.IsWindowVisible(h):
                _user32.GetClassNameW(h, cls, 64)
                if cls.value == "GHOST_WindowClass":
                    found.append(h)
            return True
        _user32.EnumWindows(cb, 0)
        return found

    _hwnd_cache = {"t": 0.0, "list": []}

    def screen_to_window(sx, sy, win):
        """Screen px -> (x, y) in Blender window coords (origin bottom-left), or None."""
        now = time.monotonic()
        if now - _hwnd_cache["t"] > 2.0:
            _hwnd_cache["list"] = _blender_hwnds()
            _hwnd_cache["t"] = now
        for h in _hwnd_cache["list"]:
            rc = wintypes.RECT()
            _user32.GetClientRect(h, ctypes.byref(rc))
            if abs(rc.right - win.width) > 2 or abs(rc.bottom - win.height) > 2:
                continue  # another Blender window
            pt = wintypes.POINT(sx, sy)
            _user32.ScreenToClient(h, ctypes.byref(pt))
            if 0 <= pt.x < rc.right and 0 <= pt.y < rc.bottom:
                return pt.x, rc.bottom - pt.y
        return None
else:
    def screen_to_window(sx, sy, win):
        return None  # Pero's engine is Windows-only


# ---------------------------------------------------------------- drawing

def _brush_radius(context):
    try:
        ts = context.tool_settings
        mode = context.mode
        paint = {"SCULPT": ts.sculpt, "PAINT_TEXTURE": ts.image_paint, "PAINT_VERTEX": ts.vertex_paint,
                 "PAINT_WEIGHT": ts.weight_paint, "PAINT_GPENCIL": getattr(ts, "gpencil_paint", None),
                 "PAINT_GREASE_PENCIL": getattr(ts, "gpencil_paint", None)}.get(mode)
        if paint is None:
            return None
        ups = ts.unified_paint_settings
        if getattr(ups, "use_unified_size", False):
            return float(ups.size)
        b = paint.brush
        return float(b.size) if b else None
    except Exception:
        return None


def _shader():
    for name in ("UNIFORM_COLOR", "2D_UNIFORM_COLOR"):
        try:
            return gpu.shader.from_builtin(name)
        except (ValueError, KeyError):
            continue
    return None


def _circle(cx, cy, r, n=64):
    return [(cx + r * math.cos(2 * math.pi * i / n), cy + r * math.sin(2 * math.pi * i / n)) for i in range(n + 1)]


def _draw():
    prefs = _prefs()
    if prefs is None or not prefs.ghost_circle:
        return
    if not state["connected"] or not state["inrange"] or state["contact"]:
        return  # while drawing, Windows moves the real cursor and Blender draws its own circle
    if time.monotonic() - state["stamp"] > 1.0:
        return
    ctx = bpy.context
    win, region = ctx.window, ctx.region
    if win is None or region is None:
        return
    radius = _brush_radius(ctx)
    if radius is None and prefs.only_paint_modes:
        return
    p = screen_to_window(state["sx"], state["sy"], win)
    if p is None:
        return
    x, y = p[0] - region.x, p[1] - region.y
    if not (0 <= x < region.width and 0 <= y < region.height):
        return
    r = radius if radius is not None else 6.0
    sh = _shader()
    if sh is None:
        return
    col = prefs.eraser_color if state["eraser"] else prefs.ghost_color
    alpha = 1.0 - 0.5 * min(1.0, state["z"])
    gpu.state.blend_set("ALPHA")
    gpu.state.line_width_set(3.0)
    b = batch_for_shader(sh, "LINE_STRIP", {"pos": _circle(x, y, r)})
    sh.bind()
    sh.uniform_float("color", (0, 0, 0, 0.45 * alpha))
    b.draw(sh)
    gpu.state.line_width_set(1.5)
    sh.uniform_float("color", (col[0], col[1], col[2], alpha))
    b.draw(sh)
    dot = batch_for_shader(sh, "TRIS", {"pos": [(x - 1.5, y - 1.5), (x + 1.5, y - 1.5), (x + 1.5, y + 1.5), (x - 1.5, y - 1.5), (x + 1.5, y + 1.5), (x - 1.5, y + 1.5)]})
    dot.draw(sh)
    gpu.state.line_width_set(1.0)
    gpu.state.blend_set("NONE")


# ---------------------------------------------------------------- main-thread timer: redraws + operators

def _tick():
    if _stop.is_set():
        return None
    if state["dirty"]:
        state["dirty"] = False
        wm = bpy.context.window_manager
        for w in wm.windows:
            for a in w.screen.areas:
                if a.type == "VIEW_3D":
                    a.tag_redraw()
    while not ops.empty():
        _run_op(ops.get_nowait())
    return 1 / 120


def _run_op(spec):
    parts = spec.split()
    if not parts:
        return
    opid, mode = parts[0], (parts[1] if len(parts) > 1 else "EXEC_DEFAULT")
    if opid.startswith("bpy.ops."):
        opid = opid[8:]
    mod, _, name = opid.partition(".")
    try:
        op = getattr(getattr(bpy.ops, mod), name)
    except AttributeError:
        print(f"Pero Link: unknown operator {opid}")
        return
    wm = bpy.context.window_manager
    for w in wm.windows:  # prefer a 3D view so view/sculpt operators have the right context
        for a in w.screen.areas:
            if a.type == "VIEW_3D":
                region = next((r for r in a.regions if r.type == "WINDOW"), None)
                try:
                    with bpy.context.temp_override(window=w, area=a, region=region):
                        op(mode if mode in ("EXEC_DEFAULT", "INVOKE_DEFAULT") else "EXEC_DEFAULT")
                except Exception as e:
                    print(f"Pero Link: {opid} failed: {e}")
                return
    try:
        op()
    except Exception as e:
        print(f"Pero Link: {opid} failed: {e}")


# ---------------------------------------------------------------- UI

def _prefs():
    a = bpy.context.preferences.addons.get(__name__)
    return a.preferences if a else None


class PeroLinkPreferences(bpy.types.AddonPreferences):
    bl_idname = __name__
    ghost_circle: bpy.props.BoolProperty(name="Brush circle follows the hovering Pencil", default=True)
    only_paint_modes: bpy.props.BoolProperty(name="Only in sculpt / paint modes", default=False)
    ghost_color: bpy.props.FloatVectorProperty(name="Circle color", subtype="COLOR", size=3, min=0, max=1, default=(1, 1, 1))
    eraser_color: bpy.props.FloatVectorProperty(name="Eraser color", subtype="COLOR", size=3, min=0, max=1, default=(1, 0.45, 0.4))

    def draw(self, context):
        c = self.layout.column()
        c.prop(self, "ghost_circle")
        c.prop(self, "only_paint_modes")
        r = c.row()
        r.prop(self, "ghost_color")
        r.prop(self, "eraser_color")
        c.label(text="Pressure comes via Windows Ink: Preferences > Input > Tablet API = Windows Ink or Automatic.")


class PERO_PT_panel(bpy.types.Panel):
    bl_label = "Pero"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "Pero"

    def draw(self, context):
        lay = self.layout
        if not state["connected"]:
            lay.label(text="Waiting for Pero…", icon="TIME")
            lay.label(text="Start Pero on Windows and open it on the iPad.")
            return
        lay.label(text=f"{state['peer']} · {['', 'USB', 'Wi-Fi', 'Wi-Fi TCP'][min(3, state['path'])]}", icon="CHECKMARK")
        col = lay.column(align=True)
        col.label(text=f"Pressure  {state['raw']:.2f} → {state['out']:.2f}")
        col.label(text=f"Tilt  {state['tx']}°, {state['ty']}°")
        col.label(text="Drawing" if state["contact"] else (f"Hover  {state['z'] * 100:.0f}%" if state["inrange"] else "Pen away"))
        if state["eraser"]:
            col.label(text="Eraser", icon="X")
        p = _prefs()
        if p:
            lay.prop(p, "ghost_circle", text="Follow Pencil")


_classes = (PeroLinkPreferences, PERO_PT_panel)


def register():
    global _thread, _draw_handle
    for c in _classes:
        bpy.utils.register_class(c)
    _stop.clear()
    _thread = threading.Thread(target=_reader, name="pero-link", daemon=True)
    _thread.start()
    _draw_handle = bpy.types.SpaceView3D.draw_handler_add(_draw, (), "WINDOW", "POST_PIXEL")
    bpy.app.timers.register(_tick, first_interval=0.1, persistent=True)


def unregister():
    global _draw_handle
    _stop.set()
    if bpy.app.timers.is_registered(_tick):
        bpy.app.timers.unregister(_tick)
    if _draw_handle is not None:
        bpy.types.SpaceView3D.draw_handler_remove(_draw_handle, "WINDOW")
        _draw_handle = None
    for c in reversed(_classes):
        bpy.utils.unregister_class(c)
