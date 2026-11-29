"""Drive a running engine over its loopback bridge for a timed stream test.

Usage: python tools/bridge_stream_test.py <port> <seconds>

This uses the same commands the shell sends (`apply`, `connect`, `watch`).
It does not change engine code or settings; the caller decides which engine
binary and which next-settings.json are active.
"""

import json
import socket
import sys
import time

port = int(sys.argv[1])
seconds = int(sys.argv[2]) if len(sys.argv) > 2 else 60

s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.settimeout(1.0)
s.sendall(b"apply\n")
time.sleep(0.5)
s.sendall(b"connect\n")
start = time.time()
watched = False
last = {}
while time.time() - start < seconds:
    try:
        data = s.recv(65536)
        if not data:
            break
        for line in data.decode("utf-8", "replace").splitlines():
            if line.startswith("S "):
                try:
                    last = json.loads(line[2:])
                except Exception:
                    pass
    except socket.timeout:
        pass
    if not watched and time.time() - start > 8:
        s.sendall(b"watch\n")
        watched = True

keys = ("state", "connected", "streaming", "message", "fps", "content_fps",
        "bitrate", "loss", "jitter", "decode_ms", "decode_max", "age_ms",
        "drops", "cadence_p50", "cadence_p99", "shown_fps")
print(json.dumps({k: last.get(k) for k in keys}, indent=2))
s.sendall(b"stop_watch\n")
time.sleep(0.5)
s.sendall(b"disconnect\n")
time.sleep(0.5)
s.close()
