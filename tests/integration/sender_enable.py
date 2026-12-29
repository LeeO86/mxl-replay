#!/usr/bin/env python3
"""IS-05 master_enable of the senders: false stops writing the flow and removes it, true writes it again.

usage: sender_enable.py <mxl-replay> <mxl-replay-flow-probe>

Two channels, no camera signal. After every step IS-05 (active and staged), IS-04, the status API, the metric
and the disk must say the same about every sender. SENDER_FORMAT sets the house format (1080p50 makes big flows).
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

BIN, PROBE = sys.argv[1:3]
WEB = int(os.environ.get("SENDER_WEB_PORT", "18230"))
NMOS = WEB + 2
FORMAT = os.environ.get("SENDER_FORMAT", "192x108p50")
KINDS = ("video", "audio", "data")
work = tempfile.mkdtemp(prefix="replay-sender-", dir="/dev/shm")
output = work + "/mxl/replay"
failed = []


def http(path, port=WEB, method="GET", body=None):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
            return reply.status, reply.read().decode(errors="replace")
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode()
    except OSError:
        return 0, "{}"


def get(path, port=WEB):
    return json.loads(http(path, port)[1])


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        if check():
            return time.monotonic() - start
        time.sleep(0.02)
    return None


def expect(what, ok, detail=""):
    print(("ok      " if ok else "FAILED  ") + what + ("" if ok else f": {detail}"), flush=True)
    if not ok:
        failed.append(what)


def start(video_format=FORMAT):
    env = dict(os.environ, REPLAY_FORMAT=video_format, REPLAY_INPUTS="1", REPLAY_CHANNELS="2", REPLAY_BUFFER_HOURS="0.01",
               REPLAY_STORAGE_DIR=work + "/media", REPLAY_STATE_DIR=work + "/state", REPLAY_STORAGE_MIN_MBPS="0",
               MXL_DOMAIN_SCAN_PATH=work + "/mxl", MXL_OUTPUT_DOMAIN_DIR=output, NMOS_REGISTRY_ADDRESS="", NMOS_PORT=str(NMOS),
               NMOS_HOST_ADDRESS="192.0.2.10", NMOS_SEED="sender-enable", WEB_PORT=str(WEB))
    replay = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
    if wait_for(lambda: http("/readyz")[0] == 200, 20) is None:
        expect("ready after the start", False, http("/readyz"))
    return replay


def stop(replay, how=signal.SIGTERM):
    replay.send_signal(how)
    return replay.wait(20)


def senders():
    """(channel, kind) -> the IS-04 sender"""
    items = {item["id"]: item for item in get("/x-nmos/node/v1.3/senders", NMOS)}
    return {(entry["channel"], kind): items[entry[kind + "_sender"]] for entry in get("/api/v1/nmos")["senders"] for kind in KINDS}


def patch(sender, body):
    return http(f"/x-nmos/connection/v1.2/single/senders/{senders()[sender]['id']}/staged", NMOS, "PATCH",
                dict(body, activation={"mode": "activate_immediate"}))[0]


def switch(sender, enable):
    return patch(sender, {"master_enable": enable})


def on_disk(flow):
    return os.path.exists(f"{output}/{flow}.mxl-flow/data")


def metric(name):
    for line in http("/metrics")[1].splitlines():
        if line.startswith(f"mxl_replay_{name} "):
            return float(line.split()[-1])
    return None


def differences(off):
    """What does not say that exactly the senders in `off` are off."""
    found = []
    status = {item["index"]: item for item in get("/api/v1/status")["channels"]}
    items = senders()
    if len(items) != 6:
        found.append(f"{len(items)} senders")
    for (channel, kind), item in items.items():
        want = (channel, kind) not in off
        active, staged = (get(f"/x-nmos/connection/v1.2/single/senders/{item['id']}/{name}", NMOS) for name in ("active", "staged"))
        flow = active["transport_params"][0]["mxl_flow_id"]
        said = {"IS-05 active": active["master_enable"], "staged": staged["master_enable"], "IS-04": item["subscription"]["active"], "disk": on_disk(flow),
                "status": status[channel].get("senders", {}).get(kind), "metric": metric(f'sender_enabled{{channel="{channel}",sender="{kind}"}}') == 1}
        if any(value is not want for value in said.values()) or item["flow_id"] != flow:
            found.append(f"channel {channel} {kind} should be {want}: {said}, flows {item['flow_id']} {flow}")
        if get(f"/x-nmos/node/v1.3/flows/{flow}", NMOS).get("id") != flow:
            found.append(f"channel {channel} {kind}: the flow is not in NMOS")
    return found


def agree(when, off):
    wait_for(lambda: not differences(off), 1)
    expect(when, not differences(off), differences(off))
    expect(f"{when}: ready", http("/readyz")[0] == 200, http("/readyz"))


def readable(flow, *count):
    """A video flow: `count` new grains; an audio flow: samples."""
    return subprocess.run([PROBE, output, flow, *count], capture_output=True, check=False).returncode == 0


def resyncs():
    return sum(metric(f'output_resyncs_total{{channel="{channel}"}}') or 0 for channel in (1, 2))


def main():
    replay = start()
    video, audio, data, second = (1, "video"), (1, "audio"), (1, "data"), (2, "video")
    try:
        # Without any camera signal: IS-04 follows master_enable only.
        agree("at the start every sender is on", [])
        flow, sound = senders()[video]["flow_id"], senders()[audio]["flow_id"]
        patch(video, {"transport_params": [{"mxl_domain_id": "auto", "mxl_flow_id": "auto"}]})
        agree("an activation without master_enable changes nothing", [])

        # Two readers have the flow open while it is switched off, and the camera reads it.
        domain = get("/api/v1/nmos")["domain_id"]
        receiver = next(item["id"] for item in get("/api/v1/nmos")["receivers"] if item["kind"] == "video")
        http(f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", NMOS, "PATCH",
             {"sender_id": None, "master_enable": True, "activation": {"mode": "activate_immediate"},
              "transport_params": [{"mxl_domain_id": domain, "mxl_flow_id": flow}]})

        def recording():
            return get("/api/v1/status")["cameras"][0]["recording"]
        expect("the camera records channel 1", wait_for(recording, 5) is not None)
        readers = [subprocess.Popen([PROBE, output, flow, "100000"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for _ in range(2)]
        time.sleep(1)
        expect("two readers read it", all(reader.poll() is None for reader in readers))
        before = resyncs()
        expect("PATCH false", switch(video, False) == 200)
        agree("video 1 off, the others go on", [video])
        expect("both readers get no more grains", wait_for(lambda: all(reader.poll() is not None for reader in readers), 3) is not None)
        expect("the camera stops recording", wait_for(lambda: not recording(), 3) is not None)
        expect("audio 1 and video 2 go on", readable(sound) and readable(senders()[second]["flow_id"], "10"))
        expect("the preview of channel 1 goes on", http("/api/v1/channels/1/preview.jpg")[0] == 200, http("/api/v1/channels/1/preview.jpg")[0])
        expect("PATCH false again", switch(video, False) == 200)
        agree("off twice", [video])
        begin = time.monotonic()
        switch(video, True)
        wait_for(lambda: on_disk(flow) and readable(flow, "1"), 3)
        took = time.monotonic() - begin
        expect("a grain within 1 s", took < 1, f"{took:.2f} s")
        agree("on again, the same flow id", [])
        expect("the flow id is the same", senders()[video]["flow_id"] == flow)
        expect("the camera records again", wait_for(recording, 4) is not None)
        for _ in range(5):
            switch(video, False)
            switch(video, True)
        agree("off and on in a row", [])
        expect("the other flows lost nothing meanwhile", resyncs() == before, f"{before} -> {resyncs()} resyncs")

        for sender in (audio, data, second):
            switch(sender, False)
        agree("audio 1, data 1 and video 2 off", [audio, data, second])
        expect("exit 143", stop(replay) == 143, replay.returncode)
        replay = start()
        agree("off after a restart", [audio, data, second])
        stop(replay)
        replay = start("320x180p25")
        agree("off in another house format", [audio, data, second])
        for sender in (audio, data, second):
            switch(sender, True)
        agree("on after the restart", [])
        expect("video 2 has pictures", readable(senders()[second]["flow_id"], "10"))

        # Killed: the flows stay on the disk. The next start removes the one that is off.
        stop(replay, signal.SIGKILL)
        with open(work + "/state/senders.json", "w") as state:
            state.write('{"off":["1 video"]}\n')
        replay = start("320x180p25")
        agree("a flow left on the disk whose sender is off", [video])
        switch(video, True)
        agree("all on", [])
        stop(replay)
    finally:
        if replay.poll() is None:
            replay.kill()
            replay.wait()
        log.close()
    with open(work + "/log.txt") as text:
        lines = [json.loads(line) for line in text if line.startswith("{")]
    for event in ("sender_disabled", "sender_enabled"):
        expect(f"{event} is logged with the client", any(line.get("event") == event and line.get("client") == "127.0.0.1" for line in lines),
               [line for line in lines if "sender" in line.get("event", "")][:3])
    if failed:
        print("\n".join(map(str, lines[-20:])), file=sys.stderr)
    print(f"failed: {len(failed)}" if failed else "sender enable: ok")
    return 1 if failed else 0


log = open(work + "/log.txt", "w")
sys.exit(main())
