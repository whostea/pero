"""Stand-in iPad for testing screen streaming headless.

Speaks just enough of the Pero protocol (TCP 47810: HELLO_ACK + PONG) to keep a session up, listens on the
video port 47812, asks for a given size and writes the H.264 stream to a file you can play or probe:

    pero-host.exe --dry --nogui --config=<dir with pero.ini: host=127.0.0.1, useUsb=0, stream=1>
    python tools/fake_video.py out.h264 [seconds] [width] [height]
    ffprobe -count_frames out.h264
"""
import socket, struct, sys, threading, time

MAGIC = 0x4F524550
out_path = sys.argv[1] if len(sys.argv) > 1 else "fake_video.h264"
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 5
W = int(sys.argv[3]) if len(sys.argv) > 3 else 2388
H = int(sys.argv[4]) if len(sys.argv) > 4 else 1668


def frame(t, payload=b""):
    return struct.pack("<HB", len(payload) + 1, t) + payload


def control():
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", 47810)); ls.listen(1)
    c, _ = ls.accept()
    hdr = c.recv(3); ln, t = struct.unpack("<HB", hdr)
    body = b""
    while len(body) < ln - 1: body += c.recv(ln - 1 - len(body))
    name = b"FakeVideoPad"
    c.sendall(frame(2, struct.pack("<IHHBff", MAGIC, 1, 0, 3, 1194.0, 834.0) + bytes([len(name)]) + name))
    buf = b""
    while True:
        d = c.recv(4096)
        if not d: return
        buf += d
        while len(buf) >= 3:
            ln, t = struct.unpack_from("<HB", buf)
            if len(buf) < 2 + ln: break
            body, buf = buf[3:2 + ln], buf[2 + ln:]
            if t == 4: c.sendall(frame(5, body))


threading.Thread(target=control, daemon=True).start()
vs = socket.socket(); vs.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
vs.bind(("127.0.0.1", 47812)); vs.listen(1)
print("waiting for video connection"); sys.stdout.flush()
v, _ = vs.accept()
v.sendall(struct.pack("<IB", 6, 1) + struct.pack("<HHB", W, H, 60))  # V_HELLO
t0 = time.time(); frames = keys = total = 0; first = None; info = None
gaps = []; last = None
with open(out_path, "wb") as f:
    buf = b""
    while time.time() - t0 < seconds:
        d = v.recv(1 << 20)
        if not d: break
        buf += d
        while len(buf) >= 5:
            ln, = struct.unpack_from("<I", buf); t = buf[4]
            if len(buf) < 4 + ln: break
            body, buf = buf[5:4 + ln], buf[4 + ln:]
            if t == 5: info = struct.unpack("<HHB", body[:5])
            elif t == 3:
                now = time.time()
                if first is None: first = now - t0
                if last is not None: gaps.append(now - last)
                last = now
                frames += 1; keys += body[0] & 1; total += len(body) - 9
                f.write(body[9:])
                if frames == 30: v.sendall(struct.pack("<IB", 1, 4))  # V_KEYREQ mid-stream
dur = time.time() - t0
print(f"info={info} frames={frames} keyframes={keys} first_frame_after={first if first is None else round(first, 3)}s "
      f"avg={total / max(1, frames) / 1024:.1f} KB/frame rate={frames / dur:.1f} fps "
      f"max_gap={max(gaps) * 1000 if gaps else 0:.0f} ms")
