"""Stand-in for the iPad app: speaks the Pero protocol so the Windows host can be tested headless.

Run the host with --dry --nogui and host=127.0.0.1 in pero-host.ini, then run this.
It draws a few strokes (some over UDP with drops, some over TCP), hovers, and sends an undo.
"""
import math, random, socket, struct, sys, threading, time

TCP_PORT, UDP_PORT = 47810, 47811
MAGIC = 0x4F524550
seq = 0
ring = []
lock = threading.Lock()
session = None
udp_peer = None
log = []


def frame(t, payload=b""):
    return struct.pack("<HB", len(payload) + 1, t) + payload


def sample(x, y, p, flags, z=0.0):
    global seq
    seq += 1
    return struct.pack("<IIfffffffB", seq, int(time.perf_counter() * 1e6) & 0xFFFFFFFF, x, y, p,
                       math.radians(50), math.radians(30), z, 0.0, flags | 16)


def main():
    global session, udp_peer
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", TCP_PORT)); ls.listen(1)
    us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); us.bind(("127.0.0.1", UDP_PORT))
    print("fake iPad listening"); sys.stdout.flush()
    c, _ = ls.accept(); c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    hdr = c.recv(3); ln, t = struct.unpack("<HB", hdr)
    body = b""
    while len(body) < ln - 1: body += c.recv(ln - 1 - len(body))
    magic, ver, session, pcudp, w, h, transport = struct.unpack_from("<IHIHHHB", body)
    print(f"HELLO session={session:#x} pcudp={pcudp} screen={w}x{h} transport={transport}")
    name = b"FakePad"
    c.sendall(frame(2, struct.pack("<IHHBff", MAGIC, 1, UDP_PORT, 3, 1194.0, 834.0) + bytes([len(name)]) + name))

    def udp_rx():
        global udp_peer
        while True:
            d, a = us.recvfrom(2048)
            sid, = struct.unpack_from("<I", d)
            if sid != session: continue
            udp_peer = a
            ln, t = struct.unpack_from("<HB", d, 4)
            if t == 4:  # ping -> pong
                us.sendto(struct.pack("<I", session) + frame(5, d[7:7 + ln - 1]), a)
    threading.Thread(target=udp_rx, daemon=True).start()

    def tcp_rx():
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
                elif t == 7:
                    rtt, path, hm = struct.unpack_from("<fBB", body); log.append(("status", rtt, path, hm, body[6:]))
                elif t == 8: log.append(("config", struct.unpack("<HH", body)))
    threading.Thread(target=tcp_rx, daemon=True).start()

    for _ in range(100):
        if udp_peer: break
        time.sleep(0.02)
    print("udp path:", udp_peer)

    def send_udp(new):
        ring.extend(new); del ring[:-8]
        if random.random() < 0.3: return  # simulate 30% loss; redundancy must cover it
        us.sendto(struct.pack("<I", session) + frame(3, bytes([len(ring)]) + b"".join(ring)), udp_peer)

    def send_tcp(new):
        c.sendall(frame(3, bytes([len(new)]) + b"".join(new)))

    def stroke(send, cx, cy):
        for i in range(30):  # hover approach
            send([sample(cx + i * 0.001, cy, 0, 2, z=1 - i / 30)]); time.sleep(0.004)
        for i in range(60):  # contact, coalesced in pairs like 240 Hz pencil @120 Hz display
            a = i / 60 * math.pi
            pts = [sample(cx + 0.03 + 0.2 * (a + k * 0.01), cy + 0.1 * math.sin(a * 2), math.sin(a) * 0.9 + 0.05, 1 | 2) for k in range(2)]
            send(pts); time.sleep(0.008)
        send([sample(cx + 0.25, cy, 0, 2)])  # lift -> hover
        for _ in range(10): send([]) if send is send_udp else None; time.sleep(0.033)  # idle keepalive repeats ring
        send([sample(cx + 0.25, cy, 0, 0)])  # out of range
        for _ in range(5): send([]) if send is send_udp else None; time.sleep(0.033)

    stroke(send_udp, 0.2, 0.3)
    stroke(send_tcp, 0.2, 0.6)
    c.sendall(frame(6, b"\x01"))

    def trig(name, down):
        c.sendall(frame(11, bytes([len(name)]) + name.encode() + bytes([down])))
    trig("pencil.doubleTap", 1); trig("pencil.doubleTap", 0)  # eraser toggle
    trig("express.0", 1); trig("express.0", 0)                # Undo key
    for ph, sc in ((0, 1.0), (1, 1.3), (1, 1.3), (2, 1.0)):   # pinch -> ctrl+wheel
        c.sendall(frame(12, struct.pack("<BBffff", 1, ph, sc, 0, 0.5, 0.5)))
    time.sleep(0.2)
    time.sleep(1.2)
    print("pc messages:", log[-3:])
    print("last seq sent:", seq)
    c.sendall(frame(9)); c.close()


if __name__ == "__main__":
    main()
