#!/usr/bin/env python3
"""Audio tracks (REPLAY_AUDIO_TRACKS): 5.1.4, stereo and two mono tracks as separate MXL flows, in and out.

usage: audio_tracks.py <mxl-replay> <mxl-replay-flow-writer> <mxl-replay-flow-probe>

One camera, channel 1 live. Each track's receiver gets a flow with another number of channels than it has (or none);
every output flow must have its own channels, at the level of the source's.
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request

BIN, WRITER, PROBE = sys.argv[1:4]
WEB = int(os.environ.get("TRACKS_WEB_PORT", "18175"))
NMOS = WEB + 2
DOMAIN_ID = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
OUTPUT_ID = "44444444-4444-4444-8444-444444444444"
LAYOUT = [{"key": "main", "label": "Main", "format": "5.1.4"}, {"key": "audio", "label": "Stereo", "format": "stereo"},
          {"key": "m1", "label": "Mono 1", "format": "mono"}, {"key": "m2", "label": "Mono 2", "format": "mono"}]
CHANNELS = {"Main": 10, "Stereo": 2, "Mono 1": 1, "Mono 2": 1}
# Track: (channels of its source, level of the first in percent), the peaks of its output.
SOURCES = {"Main": (10, 4), "Stereo": (1, 30), "Mono 1": (2, 20)}
WANTED = {"Main": [0.04 * c for c in range(1, 11)], "Stereo": [0.3, 0.3], "Mono 1": [0.2], "Mono 2": [0.0]}

work = tempfile.mkdtemp(prefix="replay-tracks-", dir=os.environ.get("INPUTS_DIR", "/dev/shm"))
source, output = work + "/mxl/cam", work + "/mxl/replay"
failed = []


def http(path, body=None, method="GET", port=WEB):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
        return json.loads(reply.read())


def resources(kind):
    return {item["label"]: item for item in http(f"/x-nmos/node/v1.3/{kind}", port=NMOS)}


def staged(kind, item, enable, **params):
    http(f"/x-nmos/connection/v1.2/single/{kind}/{item['id']}/staged", {"master_enable": enable, "activation": {"mode": "activate_immediate"},
                                                                      "transport_params": [params]}, "PATCH", NMOS)


def peaks(flow):
    result = subprocess.run([PROBE, output, flow, "all"], capture_output=True, text=True, check=False)
    return [float(value) for value in result.stdout.split()] if result.returncode == 0 else []


def close(values, wanted):
    return len(values) == len(wanted) and all(abs(a - b) < 0.01 for a, b in zip(values, wanted))


def wait_for(check, seconds):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if check():
            return True
        time.sleep(0.05)
    return False


def expect(what, ok, detail=""):
    print(f"{what}: {'ok' if ok else 'FAILED'} {detail}", flush=True)
    if not ok:
        failed.append(what)


def flow_id(number):
    return f"bbbbbbbb-bbbb-4bbb-8bbb-{number:012d}"


os.makedirs(source)
with open(source + "/domain_def.json", "w") as out:
    json.dump({"id": DOMAIN_ID, "label": "source"}, out)
with open(source + "/options.json", "w") as out:
    out.write('{"urn:x-mxl:option:history_duration/v1.0":200000000}')
writers = {}
for number, (label, (channels, percent)) in enumerate(SOURCES.items(), 1):
    writers[label] = subprocess.Popen([WRITER, "--domain", source, "--flow", flow_id(10 * number), "--audio-flow", flow_id(10 * number + 1),
                                       "--audio-channels", str(channels), "--audio-percent", str(percent)])
env = dict(os.environ, REPLAY_AUDIO_TRACKS=json.dumps(LAYOUT), REPLAY_FORMAT="192x108p50", REPLAY_INPUTS="1", REPLAY_CHANNELS="1", REPLAY_BUFFER_HOURS="0.01",
           REPLAY_STORAGE_DIR=work + "/media", REPLAY_STATE_DIR=work + "/state", REPLAY_STORAGE_MIN_MBPS="0", WEB_PORT=str(WEB), NMOS_PORT=str(NMOS),
           NMOS_SEED="tracks", MXL_DOMAIN_SCAN_PATH=work + "/mxl", MXL_OUTPUT_DOMAIN_DIR=output, MXL_OUTPUT_DOMAIN_ID=OUTPUT_ID,
           MXL_HISTORY_DURATION="200000000", HOST_ID="tracks", NMOS_HOST_ADDRESS="192.0.2.10")
env.pop("NMOS_REGISTRY_ADDRESS", None)
with open(work + "/log.txt", "w") as log:
    replay = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
try:
    def ready():
        try:
            return bool(http("/readyz"))
        except OSError:
            return False

    if not wait_for(ready, 15):
        raise SystemExit("the replay did not start:\n" + open(work + "/log.txt").read())
    receivers, senders = resources("receivers"), resources("senders")
    names = sorted(CHANNELS)
    expect("one receiver and one sender per track", sorted(receivers) == sorted(["Cam 1 Video"] + [f"Cam 1 {n}" for n in names])
           and len(senders) == 2 + len(names), f"{sorted(receivers)} {sorted(senders)}")
    flows = {name: next(item["flow_id"] for label, item in senders.items() if label.endswith(" " + name)) for name in names}
    by_id = {item["id"]: item for item in resources("flows").values()}
    sources = {item["id"]: item for item in resources("sources").values()}
    expect("channels of the IS-04 sources", all(len(sources[by_id[flows[name]]["source_id"]]["channels"]) == CHANNELS[name] for name in names))
    staged("receivers", receivers["Cam 1 Video"], True, mxl_domain_id=DOMAIN_ID, mxl_flow_id=flow_id(10))
    for number, label in enumerate(SOURCES, 1):
        staged("receivers", receivers["Cam 1 " + label], True, mxl_domain_id=DOMAIN_ID, mxl_flow_id=flow_id(10 * number + 1))
    wait_for(lambda: all(close(peaks(flows[name]), WANTED[name]) for name in names), 10)
    for name in names:
        expect(f"output {name}", close(peaks(flows[name]), WANTED[name]), str(peaks(flows[name])))
    status = http("/api/v1/status")
    expect("track states", status["cameras"][0]["audio_states"][:3] == ["running"] * 3, str(status["cameras"][0]["audio_states"]))
    expect("meters", len(status["channels"][0]["levels"]) == 14 and abs(status["channels"][0]["levels"][9] + 8) < 0.5, str(status["channels"][0]["levels"]))

    # One track's source is late for a moment: the log says which flow, and how the read ended.
    writers["Stereo"].send_signal(signal.SIGSTOP)
    time.sleep(0.2)
    writers["Stereo"].send_signal(signal.SIGCONT)
    line = lambda: next((entry for entry in map(json.loads, open(work + "/log.txt")) if entry["event"] == "recording_audio_missing" and entry["track"] == "audio"), {})
    wait_for(line, 5)
    expect("audio missing for a moment: logged", line().get("flow") == flow_id(21) and line()["reason"] == "too_early" and int(line()["frames"]) > 0
           and -20 < int(line()["read_after_ms"]) < 200, str(line()))

    # One track's source goes away: only this one is silent.
    writers["Stereo"].send_signal(signal.SIGKILL)
    quiet = wait_for(lambda: close(peaks(flows["Stereo"]), [0, 0]), 5)
    expect("one source gone: its track is silent, the others go on", quiet and close(peaks(flows["Main"]), WANTED["Main"]) and close(peaks(flows["Mono 1"]), [0.2]))
    # One track's sender off: only its flow goes.
    staged("senders", next(item for label, item in senders.items() if label.endswith(" Main")), False)
    gone = wait_for(lambda: not os.path.exists(f"{output}/{flows['Main']}.mxl-flow"), 5)
    expect("one sender off: its flow is removed, the others go on", gone and close(peaks(flows["Mono 1"]), [0.2])
           and http("/api/v1/status")["channels"][0]["senders"] == {"video": True, "audio-main": False, "audio": True, "audio-m1": True, "audio-m2": True, "data": True})
    replay.send_signal(signal.SIGTERM)
    code = replay.wait(20)
    expect("exit code after SIGTERM", code == 143, str(code))
finally:
    for process in [*writers.values(), replay]:
        if process.poll() is None:
            process.kill()
            process.wait()
if failed:
    print(open(work + "/log.txt").read()[-3000:])
    sys.exit(1)
print("audio tracks: ok")
