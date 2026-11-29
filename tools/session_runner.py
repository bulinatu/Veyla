"""Run one timed stream session and print the engine's summary.

Usage: python tools/session_runner.py <engine.exe> <port> <seconds> <label>

The engine is started headless, driven through the same bridge commands the
shell uses, then stopped. Settings and content stay untouched between runs.
"""

import json
import os
import re
import socket
import subprocess
import sys
import time

engine = sys.argv[1]
port = int(sys.argv[2])
seconds = int(sys.argv[3])
label = sys.argv[4]

log_path = os.path.join(os.environ["APPDATA"], "BetterRemotePlayNext", "next.log")
start_offset = os.path.getsize(log_path) if os.path.exists(log_path) else 0

proc = subprocess.Popen(
    [engine, "--engine", "--bridge-port", str(port)],
    cwd=os.path.dirname(engine),
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)

sock = None
for _ in range(60):
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=0.5)
        break
    except OSError:
        time.sleep(0.25)
if sock is None:
    proc.kill()
    print(json.dumps({"label": label, "error": "bridge not reachable"}))
    sys.exit(1)

sock.settimeout(1.0)
sock.sendall(b"apply\n")
time.sleep(0.3)
sock.sendall(b"connect\n")
start = time.time()
watched = False
last = {}
while time.time() - start < seconds:
    try:
        data = sock.recv(65536)
        if data:
            for line in data.decode("utf-8", "replace").splitlines():
                if line.startswith("S "):
                    try:
                        last = json.loads(line[2:])
                    except Exception:
                        pass
    except socket.timeout:
        pass
    if not watched and time.time() - start > 8:
        sock.sendall(b"watch\n")
        watched = True

sock.sendall(b"stop_watch\n")
time.sleep(0.4)
sock.sendall(b"disconnect\n")
time.sleep(0.8)
sock.close()
time.sleep(0.5)
proc.terminate()
try:
    proc.wait(timeout=5)
except subprocess.TimeoutExpired:
    proc.kill()

text = ""
if os.path.exists(log_path):
    with open(log_path, "r", encoding="utf-8", errors="replace") as handle:
        handle.seek(start_offset)
        text = handle.read()
summaries = re.findall(r"stream: summary.*", text)
present = re.findall(r"present: state=.*", text)
print(json.dumps({
    "label": label,
    "summary": summaries[-1] if summaries else "",
    "present": present[-1] if present else "",
    "final": {k: last.get(k) for k in ("state", "message", "fps", "content_fps",
                                        "decode_ms", "decode_max", "age_ms",
                                        "drops", "cadence_p50", "cadence_p99")},
}, indent=2))
