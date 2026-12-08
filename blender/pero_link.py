bl_info = {
    "name": "Pero Link",
    "author": "Pero contributors",
    "version": (1, 1, 0),
    "blender": (3, 6, 0),
    "location": "3D View > Sidebar (N) > Pero",
    "description": "Live link to Pero (iPad + Apple Pencil tablet): the brush cursor follows the hovering Pencil, "
                   "F resizes the brush by dragging the Pencil, live pressure/tilt, express keys can run operators",
    "category": "Interface",
    "doc_url": "https://github.com/whostea/pero",
}

# Pero's engine runs a local line protocol on 127.0.0.1:47830 (see PROTOCOL.md, "Local hub").
# We read pen state and "op" commands, and tell the engine whether Blender's own brush cursor should follow the
# hovering Pencil. Pressure itself still reaches Blender through Windows Ink.

import blf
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

HUB = ("127.0.0.1", int(os.environ.get("PERO_HUB_PORT", "47830")))  # the variable is for tests

state = {
    "connected": False, "peer": "", "path": 0,
    "sx": 0, "sy": 0, "raw": 0.0, "out": 0.0, "z": 0.0,
    "contact": False, "inrange": False, "eraser": False, "tx": 0, "ty": 0,
    "stamp": 0.0, "dirty": False,
    "seen": 0.0,      # last time the Pencil was in range
    "native": False,  # preference mirrored for the network thread: Blender's own cursor follows the Pencil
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
            sent = None
            while not _stop.is_set():
                if state["native"] != sent:  # also tells the engine which process we are
                    sent = state["native"]
                    s.sendall(f"blender {os.getpid()} cursor={1 if sent else 0}\n".encode())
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
        if state["inrange"] or state["contact"]:
            state["seen"] = state["stamp"]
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

_PAINT = {"SCULPT": "sculpt", "PAINT_TEXTURE": "image_paint", "PAINT_VERTEX": "vertex_paint", "PAINT_WEIGHT": "weight_paint"}
_PAINT_CIRCLE_ONLY = {"PAINT_GPENCIL": "gpencil_paint", "PAINT_GREASE_PENCIL": "gpencil_paint"}


def _paint(context, circle=False):
    name = _PAINT.get(context.mode) or (_PAINT_CIRCLE_ONLY.get(context.mode) if circle else None)
    return getattr(context.tool_settings, name, None) if name else None


def _owner(context, what, circle=False):
    """The datablock that holds the brush "size" or "strength" right now: unified settings or the brush."""
    paint = _paint(context, circle)
    if paint is None or paint.brush is None:
        return None
    # Blender 5 keeps unified settings per paint mode, older versions on the tool settings
    ups = getattr(paint, "unified_paint_settings", None) or getattr(context.tool_settings, "unified_paint_settings", None)
    if ups is not None and getattr(ups, "use_unified_" + what, False):
        return ups
    return paint.brush


def _size_is_diameter():
    return bpy.types.Brush.bl_rna.properties["size"].subtype == "PIXEL_DIAMETER"  # Blender 5


def _radius_px(size):
    return size * 0.5 if _size_is_diameter() else float(size)


def _brush_radius(context):
    try:
        o = _owner(context, "size", circle=True)
        return _radius_px(o.size) if o is not None else None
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


def _ring(sh, x, y, r, col, alpha):
    """A thin ring with a dark underlay so it reads on any background."""
    b = batch_for_shader(sh, "LINE_STRIP", {"pos": _circle(x, y, r)})
    gpu.state.line_width_set(3.0)
    sh.uniform_float("color", (0, 0, 0, 0.45 * alpha))
    b.draw(sh)
    gpu.state.line_width_set(1.5)
    sh.uniform_float("color", (col[0], col[1], col[2], alpha))
    b.draw(sh)


def _dot(sh, x, y, col, alpha, h=1.5):
    sh.uniform_float("color", (col[0], col[1], col[2], alpha))
    batch_for_shader(sh, "TRIS", {"pos": [(x - h, y - h), (x + h, y - h), (x + h, y + h), (x - h, y - h), (x + h, y + h), (x - h, y + h)]}).draw(sh)


def _pen_in_region(ctx):
    """The hovering Pencil in region pixels, or None when it is not over this region."""
    win, region = ctx.window, ctx.region
    if win is None or region is None:
        return None
    p = screen_to_window(state["sx"], state["sy"], win)
    if p is None:
        return None
    x, y = p[0] - region.x, p[1] - region.y
    return (x, y) if 0 <= x < region.width and 0 <= y < region.height else None


def _draw():
    if _radial["on"]:
        _draw_radial()
        return
    prefs = _prefs()
    # with "native cursor" the engine moves the real pen over Blender, and Blender draws its own brush circle
    if prefs is None or prefs.native_cursor or not prefs.ghost_circle:
        return
    if not state["connected"] or not state["inrange"] or state["contact"]:
        return  # while drawing, Windows moves the real cursor and Blender draws its own circle
    if time.monotonic() - state["stamp"] > 1.0:
        return
    ctx = bpy.context
    radius = _brush_radius(ctx)
    if radius is None and prefs.only_paint_modes:
        return
    p = _pen_in_region(ctx)
    sh = _shader()
    if p is None or sh is None:
        return
    col = prefs.eraser_color if state["eraser"] else prefs.ghost_color
    alpha = 1.0 - 0.5 * min(1.0, state["z"])
    gpu.state.blend_set("ALPHA")
    sh.bind()
    _ring(sh, p[0], p[1], radius if radius is not None else 6.0, col, alpha)
    _dot(sh, p[0], p[1], col, alpha)
    gpu.state.line_width_set(1.0)
    gpu.state.blend_set("NONE")


# ---------------------------------------------------------------- F: resize the brush by dragging the Pencil

STRENGTH_PX = 200.0  # drag length that means strength 1.0

# one resize at a time; the draw callback reads this
_radial = {"on": False, "target": "size", "area": 0, "region": 0, "pos": (0, 0), "center": None, "drag": False,
           "v0": 0.0, "len0": 1.0, "value": 0.0, "length": 1.0}


def _pen_recent():
    return state["connected"] and time.monotonic() - state["seen"] < 10.0


def _radial_length(owner, target):
    return max(1.0, _radius_px(owner.size)) if target == "size" else max(1.0, owner.strength * STRENGTH_PX)


def _draw_radial():
    r = _radial
    ctx = bpy.context
    if ctx.area is None or ctx.area.as_pointer() != r["area"] or ctx.region.as_pointer() != r["region"]:
        return
    sh = _shader()
    if sh is None:
        return
    pos = r["pos"]
    if not r["drag"] and state["inrange"] and time.monotonic() - state["stamp"] < 0.5:
        pos = _pen_in_region(ctx) or pos  # ghost-only hover sends Blender no mouse moves: follow the Pencil itself
    length = r["length"]
    cx, cy = r["center"] if r["center"] is not None else (pos[0] - length, pos[1])
    gpu.state.blend_set("ALPHA")
    sh.bind()
    if r["target"] == "size":
        sh.uniform_float("color", (1, 1, 1, 0.10))
        batch_for_shader(sh, "TRI_FAN", {"pos": [(cx, cy)] + _circle(cx, cy, length)}).draw(sh)
        _ring(sh, cx, cy, length, (1, 1, 1), 1.0)
        label = f"{r['value']:.0f} px"
    else:
        _ring(sh, cx, cy, STRENGTH_PX, (1, 1, 1), 0.35)   # full strength
        sh.uniform_float("color", (1, 1, 1, 0.14))
        batch_for_shader(sh, "TRI_FAN", {"pos": [(cx, cy)] + _circle(cx, cy, length)}).draw(sh)
        _ring(sh, cx, cy, length, (1, 1, 1), 1.0)
        label = f"{r['value']:.2f}"
    _dot(sh, cx, cy, (1, 1, 1), 0.9)
    gpu.state.line_width_set(1.0)
    gpu.state.blend_set("NONE")
    ui = bpy.context.preferences.system.ui_scale
    try:
        blf.size(0, 13 * ui)
    except TypeError:
        blf.size(0, int(13 * ui), 72)  # Blender 3.x
    w, h = blf.dimensions(0, label)
    blf.enable(0, blf.SHADOW)
    blf.shadow(0, 3, 0, 0, 0, 0.8)
    blf.color(0, 1, 1, 1, 1)
    blf.position(0, cx - w / 2, cy + 8 * ui, 0)
    blf.draw(0, label)
    blf.disable(0, blf.SHADOW)


class PERO_OT_brush_radial(bpy.types.Operator):
    """Resize the brush with the Pencil: touch the tablet and drag, lift to confirm"""
    bl_idname = "pero.brush_radial"
    bl_label = "Brush Size with the Pencil"
    bl_options = {"BLOCKING"}

    target: bpy.props.EnumProperty(items=[("size", "Size", ""), ("strength", "Strength", "")], default="size")

    @classmethod
    def poll(cls, context):
        return context.area is not None and context.area.type == "VIEW_3D" and context.region is not None \
            and context.region.type == "WINDOW" and _paint(context) is not None

    def invoke(self, context, event):
        prefs = _prefs()
        owner = _owner(context, self.target)
        # no Pencil around (mouse user) or switched off: let Blender's own radial control take the key
        if prefs is None or not prefs.pen_resize or owner is None or not _pen_recent() or _radial["on"]:
            return {"PASS_THROUGH"}
        paint = _paint(context)
        self.show_brush = paint.show_brush
        self.unproj_attr = next((n for n in ("unprojected_size", "unprojected_radius") if hasattr(owner, n)), None)
        self.unproj0 = getattr(owner, self.unproj_attr) if self.unproj_attr else 0.0
        v0 = float(getattr(owner, self.target))
        length = _radial_length(owner, self.target)
        _radial.update(on=True, target=self.target, area=context.area.as_pointer(), region=context.region.as_pointer(),
                       pos=(event.mouse_region_x, event.mouse_region_y), center=None, drag=False,
                       v0=v0, len0=length, value=v0, length=length)
        paint.show_brush = False  # our ring stands in for Blender's circle while resizing
        context.workspace.status_text_set("Pencil: touch the tablet and drag to resize  ·  lift to confirm  ·  Esc cancels")
        context.window_manager.modal_handler_add(self)
        context.area.tag_redraw()
        return {"RUNNING_MODAL"}

    def modal(self, context, event):
        r = _radial
        if event.type in {"MOUSEMOVE", "INBETWEEN_MOUSEMOVE"}:
            r["pos"] = (event.mouse_region_x, event.mouse_region_y)
            if r["drag"]:
                self.apply(context)
        elif event.type == "LEFTMOUSE":
            if event.value == "PRESS":  # the Pencil touched the tablet: the ring's edge starts under its tip
                r["pos"] = (event.mouse_region_x, event.mouse_region_y)
                r["center"] = (r["pos"][0] - r["length"], r["pos"][1])
                r["drag"] = True
            elif event.value == "RELEASE" and r["drag"]:
                return self.finish(context, True)
        elif event.value == "PRESS" and event.type in {"RET", "NUMPAD_ENTER", "SPACE"}:
            return self.finish(context, True)
        elif event.value == "PRESS" and event.type in {"ESC", "RIGHTMOUSE"}:
            return self.finish(context, False)
        if context.area is not None:
            context.area.tag_redraw()
        return {"RUNNING_MODAL"}

    def set_value(self, context, length):
        r = _radial
        owner = _owner(context, self.target)
        if owner is None:
            return
        prop = owner.bl_rna.properties[self.target]
        if self.target == "size":
            v = min(max(r["v0"] * length / r["len0"], prop.hard_min), prop.hard_max)
            owner.size = int(round(v))
            if self.unproj_attr and getattr(owner, "use_locked_size", "VIEW") == "SCENE":
                setattr(owner, self.unproj_attr, max(1e-4, self.unproj0 * v / max(1e-6, r["v0"])))
            r["value"] = _radius_px(owner.size)
            r["length"] = max(1.0, _radius_px(v))
        else:
            v = min(max(length / STRENGTH_PX, 0.0), max(1.0, r["v0"]))
            owner.strength = v
            r["value"] = v
            r["length"] = max(1.0, v * STRENGTH_PX)

    def apply(self, context):
        r = _radial
        self.set_value(context, math.hypot(r["pos"][0] - r["center"][0], r["pos"][1] - r["center"][1]))

    def finish(self, context, keep):
        r = _radial
        if not keep:
            self.set_value(context, r["len0"])
            owner = _owner(context, self.target)
            if owner is not None and self.unproj_attr:
                setattr(owner, self.unproj_attr, self.unproj0)
        r["on"] = False
        paint = _paint(context)
        if paint is not None:
            paint.show_brush = self.show_brush
        context.workspace.status_text_set(None)
        if context.area is not None:
            context.area.tag_redraw()
        return {"FINISHED"} if keep else {"CANCELLED"}


_keys = []


def _register_keys():
    kc = bpy.context.window_manager.keyconfigs.addon
    if kc is None:
        return  # background mode
    # add-on items sit in front of Blender's own F / Shift+F; ours passes the key on when no Pencil is around
    for name in ("Sculpt", "Image Paint", "Vertex Paint", "Weight Paint"):
        km = kc.keymaps.new(name=name, space_type="EMPTY")
        for target, shift in (("size", False), ("strength", True)):
            kmi = km.keymap_items.new(PERO_OT_brush_radial.bl_idname, "F", "PRESS", shift=shift)
            kmi.properties.target = target
            _keys.append((km, kmi))


def _unregister_keys():
    for km, kmi in _keys:
        try:
            km.keymap_items.remove(kmi)
        except Exception:
            pass
    _keys.clear()


# ---------------------------------------------------------------- main-thread timer: redraws + operators

def _tick():
    if _stop.is_set():
        return None
    p = _prefs()
    state["native"] = bool(p and p.native_cursor)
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
    native_cursor: bpy.props.BoolProperty(
        name="Blender's own brush cursor follows the hovering Pencil", default=True,
        description="Over Blender the Pencil hovers as a real pen, even when Pero is in ghost mode, so there is one brush circle")
    pen_resize: bpy.props.BoolProperty(
        name="F / Shift+F: resize the brush by dragging the Pencil", default=True,
        description="Press F, touch the tablet and drag; lift to confirm. Without a Pencil nearby F works as usual")
    ghost_circle: bpy.props.BoolProperty(name="Draw a hover circle instead (when the first option is off)", default=True)
    only_paint_modes: bpy.props.BoolProperty(name="Only in sculpt / paint modes", default=False)
    ghost_color: bpy.props.FloatVectorProperty(name="Circle color", subtype="COLOR", size=3, min=0, max=1, default=(1, 1, 1))
    eraser_color: bpy.props.FloatVectorProperty(name="Eraser color", subtype="COLOR", size=3, min=0, max=1, default=(1, 0.45, 0.4))

    def draw(self, context):
        c = self.layout.column()
        c.prop(self, "native_cursor")
        c.prop(self, "pen_resize")
        sub = c.column()
        sub.active = not self.native_cursor
        sub.prop(self, "ghost_circle")
        sub.prop(self, "only_paint_modes")
        r = sub.row()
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
            lay.prop(p, "native_cursor", text="Brush cursor follows the Pencil")
            lay.prop(p, "pen_resize", text="F: drag to resize")


_classes = (PeroLinkPreferences, PERO_PT_panel, PERO_OT_brush_radial)


def register():
    global _thread, _draw_handle
    for c in _classes:
        bpy.utils.register_class(c)
    _stop.clear()
    _thread = threading.Thread(target=_reader, name="pero-link", daemon=True)
    _thread.start()
    _draw_handle = bpy.types.SpaceView3D.draw_handler_add(_draw, (), "WINDOW", "POST_PIXEL")
    bpy.app.timers.register(_tick, first_interval=0.1, persistent=True)
    _register_keys()


def unregister():
    global _draw_handle
    _stop.set()
    _unregister_keys()
    _radial["on"] = False
    if bpy.app.timers.is_registered(_tick):
        bpy.app.timers.unregister(_tick)
    if _draw_handle is not None:
        bpy.types.SpaceView3D.draw_handler_remove(_draw_handle, "WINDOW")
        _draw_handle = None
    for c in reversed(_classes):
        bpy.utils.unregister_class(c)
