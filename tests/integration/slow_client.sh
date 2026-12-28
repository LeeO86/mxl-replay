#!/usr/bin/env bash
# Slow clients (1.9.1): a web UI that never reads /api/v1/events and three clients that ask for
# /metrics and never read the answer must not hold up the server. For 30 s /livez and /metrics
# answer within 100 ms and a second UI keeps getting its status messages (10 a second).
# SLOW_CLIENT_SECONDS changes the duration.
set -euo pipefail
BIN=${1:-./build/mxl-replay}
DIR=$(mktemp -d)
PORT=${REPLAY_TEST_PORT:-18173}
PID=""
cleanup() {
  if [[ -n "${PID}" ]] && kill -0 "$PID" 2>/dev/null; then
    kill -TERM "$PID" 2>/dev/null || true
    wait "$PID" || true
  fi
  rm -rf "$DIR"
}
trap cleanup EXIT

REPLAY_FORMAT=320x180p50 \
REPLAY_INPUTS=1 \
REPLAY_CHANNELS=1 \
REPLAY_BUFFER_HOURS=0.01 \
REPLAY_STORAGE_DIR="$DIR/media" \
REPLAY_STATE_DIR="$DIR/state" \
REPLAY_STORAGE_MIN_MBPS=0 \
REPLAY_SYNTHETIC=true \
WEB_PORT="$PORT" \
NMOS_ENABLE=false \
NMOS_HOST_ADDRESS=10.255.0.10 \
MXL_DOMAIN_SCAN_PATH="$DIR/mxl" \
MXL_OUTPUT_DOMAIN_DIR="$DIR/mxl/replay-ci" \
MXL_OUTPUT_DOMAIN_ID=44444444-4444-4444-4444-444444444448 \
HOST_ID=ci-replay \
"$BIN" >"$DIR/log.txt" 2>&1 &
PID=$!
for _ in $(seq 1 200); do
  if curl -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready; then
    break
  fi
  if ! kill -0 "$PID" 2>/dev/null; then
    echo "replay exited before ready"
    cat "$DIR/log.txt"
    exit 1
  fi
  sleep 0.1
done

python3 - "$PORT" "${SLOW_CLIENT_SECONDS:-30}" <<'EOF'
import socket, sys, time, urllib.request
port, seconds = int(sys.argv[1]), int(sys.argv[2])

def connect(small):
    s = socket.socket()
    if small:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.connect(("127.0.0.1", port))
    return s

def events(small):
    s = connect(small)
    s.sendall(b"GET /api/v1/events HTTP/1.1\r\nHost: t\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
    got = b""
    while b"\r\n\r\n" not in got:
        got += s.recv(512)
    assert got.startswith(b"HTTP/1.1 101"), got[:40]
    return s, got.split(b"\r\n\r\n", 1)[1]

def frames(buf):
    count = 0
    while len(buf) >= 2:
        n, head = buf[1] & 0x7F, 2
        if n == 126:
            if len(buf) < 4: break
            n, head = int.from_bytes(buf[2:4], "big"), 4
        elif n == 127:
            if len(buf) < 10: break
            n, head = int.from_bytes(buf[2:10], "big"), 10
        if len(buf) < head + n: break
        buf, count = buf[head + n:], count + 1
    return count, buf

def timed(path):
    t = time.monotonic()
    with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=1) as r:
        r.read()
        assert r.status == 200, (path, r.status)
    return time.monotonic() - t

stuck, _ = events(True)                     # never read from here on
slow = []
for _ in range(3):                          # ask for an answer and never read it
    s = connect(True)
    s.sendall(b"GET /metrics HTTP/1.1\r\nHost: t\r\n\r\n")
    slow.append(s)
reader, buf = events(False)
reader.settimeout(0.05)
ticks, worst = 0, 0.0
end = time.monotonic() + seconds
while time.monotonic() < end:
    worst = max(worst, timed("/livez"), timed("/metrics"))
    try:
        chunk = reader.recv(1 << 20)
        assert chunk, "the reading UI was disconnected"
        n, buf = frames(buf + chunk)
        ticks += n
    except socket.timeout:
        pass
print(f"worst /livez or /metrics {worst * 1000:.1f} ms, status messages to the reading UI {ticks}")
assert worst < 0.1, f"a request took {worst * 1000:.1f} ms (limit 100 ms)"
assert ticks >= seconds * 5, f"only {ticks} status messages in {seconds} s"
EOF
echo "PASS slow_client"
