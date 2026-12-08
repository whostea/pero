"""Connects to the engine's local hub and prints a summary of what it streams."""
import socket, sys, time, collections
s = socket.create_connection(("127.0.0.1", 47830)); s.settimeout(0.5)
end = time.time() + float(sys.argv[1] if len(sys.argv) > 1 else 8)
buf = b""; counts = collections.Counter(); samples = {}
while time.time() < end:
    try: d = s.recv(65536)
    except socket.timeout: continue
    if not d: break
    buf += d
    *lines, buf = buf.split(b"\n")
    for l in lines:
        t = l.decode("utf-8", "replace"); k = t.split(" ", 1)[0]; counts[k] += 1
        if k not in samples or k in ("trigger", "status"): samples[k] = t
print(dict(counts))
for k, v in samples.items(): print(" ", v[:160])
