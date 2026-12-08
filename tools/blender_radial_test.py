"""Drives Pero Link's F resize with simulated events in a real Blender window and writes what happened.

    set BLENDER_USER_SCRIPTS=<dir with addons/pero_link.py>   (a scratch folder, not your own scripts)
    set PERO_HUB_PORT=1                                      (keep the test away from a running engine)
    blender --factory-startup --no-window-focus --enable-event-simulate --python tools/blender_radial_test.py -- out.txt

Point TEMP at a scratch folder too: quitting writes quit.blend there.
"""
import bpy, addon_utils, time, sys, traceback
OUT = sys.argv[sys.argv.index("--") + 1]
addon_utils.enable("pero_link", default_set=True)
import pero_link as P
log = []
S = {}

def view():
    win = bpy.context.window_manager.windows[0]
    area = next(a for a in win.screen.areas if a.type == "VIEW_3D")
    region = next(r for r in area.regions if r.type == "WINDOW")
    return win, area, region

def owner(target="size"):
    win, area, region = view()
    with bpy.context.temp_override(window=win, area=area, region=region):
        o = P._owner(bpy.context, target)
        return getattr(o, target)

def pen(on=True):
    P.state["connected"] = on; P.state["seen"] = time.monotonic() if on else 0.0

def ev(t, v, dx=0, dy=0, **kw):
    win, area, region = view()
    win.event_simulate(type=t, value=v, x=S["cx"] + dx, y=S["cy"] + dy, **kw)

def modal_names():
    win = view()[0]
    return [m.bl_idname for m in win.modal_operators]

def s_setup():
    win, area, region = view()
    S["cx"], S["cy"] = region.x + region.width // 2, region.y + region.height // 2
    with bpy.context.temp_override(window=win, area=area, region=region):
        bpy.ops.object.mode_set(mode="SCULPT")
    ev("MOUSEMOVE", "NOTHING")
def s_f():
    S["size0"] = owner(); pen(); log.append(f"mode={bpy.context.window_manager.windows[0].view_layer.objects.active.mode} pen_recent={P._pen_recent()}"); ev("F", "PRESS")
def s_f_up(): ev("F", "RELEASE")
def s_hover():
    log.append(f"after F: ours running={P._radial['on']} modal={modal_names()}")
    ev("MOUSEMOVE", "NOTHING", 40)
def s_press():
    log.append(f"hover does not resize: {owner() == S['size0']} ({S['size0']} -> {owner()})")
    ev("LEFTMOUSE", "PRESS", 40)
def s_drag(): ev("MOUSEMOVE", "NOTHING", 90)
def s_release():
    S["dragged"] = owner()
    log.append(f"drag +50 px: {S['size0']} -> {S['dragged']} (want {S['size0'] + 50})")
    ev("LEFTMOUSE", "RELEASE", 90)
def s_shift_f():
    log.append(f"after lift: ours running={P._radial['on']} size kept={owner() == S['dragged']} show_brush={bpy.context.tool_settings.sculpt.show_brush}")
    S["str0"] = owner("strength"); pen(); ev("F", "PRESS", shift=True)
def s_str_press(): ev("F", "RELEASE", shift=True); ev("LEFTMOUSE", "PRESS", 0)
def s_str_drag(): ev("MOUSEMOVE", "NOTHING", -50)
def s_str_esc():
    log.append(f"shift+F target={P._radial['target']} drag -50 px: {S['str0']:.2f} -> {owner('strength'):.2f} (want {S['str0'] - 0.25:.2f})")
    ev("ESC", "PRESS", -50)
def s_nopen():
    log.append(f"after Esc: ours running={P._radial['on']} strength restored={abs(owner('strength') - S['str0']) < 1e-6}")
    ev("LEFTMOUSE", "RELEASE", -50)
def s_nopen2(): pen(False); ev("F", "PRESS")
def s_nopen3():
    log.append(f"F without a Pencil: ours running={P._radial['on']} modal={modal_names()}")
    ev("F", "RELEASE"); ev("ESC", "PRESS")
def s_end():
    log.append(f"end: modal={modal_names()}")

def s_idle(): ev("MOUSEMOVE", "NOTHING", 2)
def s_idle2(): ev("MOUSEMOVE", "NOTHING", 0)
def s_splash(): ev("ESC", "PRESS")
def s_splash2(): ev("ESC", "RELEASE")
steps = [s_setup, s_splash, s_splash2, s_idle, s_idle2, s_idle, s_idle2, s_f, s_f_up, s_hover, s_press, s_drag, s_release, s_shift_f, s_str_press, s_str_drag, s_str_esc, s_nopen, s_nopen2, s_nopen3, s_end]
def run():
    try:
        steps.pop(0)()
    except Exception:
        log.append(traceback.format_exc()); steps.clear()
    if steps:
        return 0.25
    open(OUT, "w").write("\n".join(log) + "\n")
    bpy.ops.wm.quit_blender()
    return None
bpy.app.timers.register(run, first_interval=1.5)
