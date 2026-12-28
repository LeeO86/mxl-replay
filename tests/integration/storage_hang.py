#!/usr/bin/env python3
"""A recording storage that hangs: /livez, the status and the metrics go on, also with a UI open.

usage: storage_hang.py <mxl-replay>

The file calls on the storage block for 13 s (tests/tools/hang_storage.c, LD_PRELOAD) while a client asks for the
camera picture, a clip's thumbnail and the status all the time, as an open UI does. Then only the file of an aux
track blocks while it plays. Needs a C compiler (cc).
"""

import io
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import wave

BIN = sys.argv[1]
WEB = int(os.environ.get("HANG_WEB_PORT", "18250"))
work = tempfile.mkdtemp(prefix="replay-hang-", dir="/dev/shm")
flag = work + "/hang"
library = tempfile.mkdtemp(prefix="replay-hang-") + "/hang.so"  # /dev/shm may be noexec
failed = []


def hang(text):
    with open(flag + ".new", "w") as file:
        file.write(text)
    os.rename(flag + ".new", flag)


def http(path, body=None, timeout=5):
    request = urllib.request.Request(f"http://127.0.0.1:{WEB}{path}", headers={"Content-Type": "application/json"},
                                     data=body if body is None or isinstance(body, bytes) else json.dumps(body).encode())
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=timeout) as reply:
            return reply.status, reply.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()
    except OSError:
        return 0, b""


def wait_for(check, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if check():
            return True
        time.sleep(0.05)
    return False


def expect(what, ok, detail=""):
    print(("ok      " if ok else "FAILED  ") + what + ("" if ok else f": {detail}"), flush=True)
    if not ok:
        failed.append(what)


def recorded():
    return sum(float(line.rsplit(" ", 1)[1]) for line in http("/metrics")[1].decode().splitlines() if line.startswith("mxl_replay_record_frames_total"))


source = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../tools/hang_storage.c")
subprocess.run(["cc", "-shared", "-fPIC", "-O1", "-o", library, source, "-ldl"], check=True)
env = dict(os.environ, REPLAY_FORMAT="192x108p50", REPLAY_INPUTS="1", REPLAY_CHANNELS="1", REPLAY_BUFFER_HOURS="0.01", REPLAY_SYNTHETIC="true",
           REPLAY_SEGMENT_SECONDS="1", REPLAY_STORAGE_DIR=work + "/media", REPLAY_STATE_DIR=work + "/state", REPLAY_STORAGE_MIN_MBPS="0",
           MXL_DOMAIN_SCAN_PATH=work + "/mxl", MXL_OUTPUT_DOMAIN_DIR=work + "/mxl/replay", NMOS_ENABLE="false", NMOS_HOST_ADDRESS="192.0.2.10",
           NMOS_SEED="storage-hang", WEB_PORT=str(WEB), LD_PRELOAD=library, HANG_STORAGE=flag)
with open(work + "/log.txt", "w") as log:
    replay = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
try:
    expect("ready", wait_for(lambda: http("/readyz")[0] == 200, 20))
    time.sleep(1)
    http("/api/v1/channels/1/marks", {"which": "in"})
    time.sleep(1)
    http("/api/v1/channels/1/marks", {"which": "out"})
    status, clip = http("/api/v1/clips", {"channel": 1, "name": "old"})
    expect("a clip", status == 201, clip)
    thumbnail = f"/api/v1/clips/{json.loads(clip)['id']}/thumbnail.jpg"
    time.sleep(3)  # the clip's segment is no longer the open one
    picture = "/api/v1/cameras/1/preview.jpg"
    expect("the camera picture", http(picture)[0] == 200)

    hang("/media")
    time.sleep(1.2)  # the picture just made is kept for a second
    pictures, slow = [], []

    def ui():
        while os.path.exists(flag):
            for path in (thumbnail, picture):
                began = time.monotonic()
                status = http(path)[0]
                if os.path.exists(flag):
                    pictures.append(status)
                slow.append(time.monotonic() - began)
            time.sleep(0.2)

    client = threading.Thread(target=ui)
    client.start()
    answers = {"/livez": [], "/api/v1/status": [], "/metrics": []}
    end = time.monotonic() + 13
    while time.monotonic() < end:
        for path, seen in answers.items():
            seen.append(http(path, timeout=1)[0])
        time.sleep(0.5)
    os.remove(flag)
    client.join()
    for path, seen in answers.items():
        expect(f"{path} answers within 1 s while the storage hangs", set(seen) == {200}, seen)
    expect("the pictures are answered 503", set(pictures) == {503}, pictures)
    expect("and at once", max(slow) < 1, f"{max(slow):.1f} s")

    expect("the pictures are back", wait_for(lambda: http(picture)[0] == 200 and http(thumbnail)[0] == 200, 5))
    before = recorded()
    expect("the recording goes on", wait_for(lambda: recorded() > before + 25, 5), before)

    wav = io.BytesIO()
    with wave.open(wav, "wb") as file:
        file.setparams((2, 2, 48000, 0, "NONE", ""))
        file.writeframes(b"\1\0" * 2 * 48000 * 2)
    status, item = http("/api/v1/uploads?name=bed.wav", wav.getvalue(), 20)
    expect("an audio item", status == 201, item)
    status, playlist = http("/api/v1/playlists", {"clips": [json.loads(clip)["id"]], "loop": True, "aux": {"source": json.loads(item)["id"], "loop": True}})
    expect("a playlist with an aux track", status == 201, playlist)
    http(f"/api/v1/playlists/{json.loads(playlist)['id']}/play", {"channel": 1})
    time.sleep(1)
    hang("/library/audio/")
    time.sleep(12)
    status, answer = http("/livez")
    os.remove(flag)
    expect("/livez is 200 while the file of the aux track hangs", status == 200, answer)
finally:
    if os.path.exists(flag):
        os.remove(flag)
    replay.send_signal(signal.SIGTERM)
    expect("exit 143", replay.wait(20) == 143, replay.returncode)
expect("no media thread was called stalled", "media_thread_stalled" not in open(work + "/log.txt").read())
print("storage hang: " + ("ok" if not failed else f"{len(failed)} FAILED"))
sys.exit(1 if failed else 0)
