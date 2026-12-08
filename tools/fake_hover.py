"""Stand-in iPad that only hovers: a Pencil circling above the screen at a fixed sample rate.

Used to check the ghost pipeline without an iPad: the engine log then reports how many hover samples per
second arrived and how many ghost frames per second were drawn.

    pero-host.exe --dry --engine --config=<dir with pero.ini: host=127.0.0.1, useUsb=0> --exit-after=12
    python tools/fake_hover.py [seconds] [samples per second]
"""
import math, socket, struct, sys, threading, time

MAGIC = 0x4F524550
seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 8
rate = float(sys.argv[2]) if len(sys.argv) > 2 else 120


def frame(t, payload=b""):
    return struct.pack("<HB", len(payload) + 1, t) + payload


ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ls.bind(("127.0.0.1", 47810)); ls.listen(1)
print("waiting for the engine"); sys.stdout.flush()
c, _ = ls.accept(); c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
hdr = c.recv(3); ln, t = struct.unpack("<HB", hdr)
body = b""
while len(body) < ln - 1: body += c.recv(ln - 1 - len(body))
name = b"FakeHoverPad"
c.sendall(frame(2, struct.pack("<IHHBff", MAGIC, 1, 0, 3, 1194.0, 834.0) + bytes([len(name)]) + name))


def rx():
    buf = b""
    while True:
        try: d = c.recv(4096)
        except OSError: return
        if not d: return
        buf += d
        while len(buf) >= 3:
            ln, t = struct.unpack_from("<HB", buf)
            if len(buf) < 2 + ln: break
            body, buf = buf[3:2 + ln], buf[2 + ln:]
            if t == 4: c.sendall(frame(5, body))


threading.Thread(target=rx, daemon=True).start()
t0 = time.perf_counter(); n = 0
while True:
    now = time.perf_counter() - t0
    if now > seconds: break
    a = now * 2.2
    x, y = 0.5 + 0.25 * math.cos(a), 0.5 + 0.3 * math.sin(a)
    n += 1
    s = struct.pack("<IIfffffffB", n, int(now * 1e6) & 0xFFFFFFFF, x, y, 0.0, 0.9, a + 1.57, 0.5, 0.0, 2 | 16)
    c.sendall(frame(3, bytes([1]) + s))
    nxt = t0 + n / rate
    while time.perf_counter() < nxt: pass  # busy wait: sleep() is too coarse for 120-240 Hz
c.sendall(frame(3, bytes([1]) + struct.pack("<IIfffffffB", n + 1, 0, 0.5, 0.5, 0.0, 1.57, 0.0, 0.0, 0.0, 0)))
time.sleep(0.2)
print(f"sent {n} hover samples at {n / seconds:.0f}/s")
