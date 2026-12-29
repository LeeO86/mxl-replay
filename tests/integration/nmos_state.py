#!/usr/bin/env python3
"""Readiness against the registry, and IS-04 and IS-05 that say the same.

usage: nmos_state.py <mxl-replay>

/readyz: 503 with a reason until the node was registered once, 200 from then on, also while the registry
is away (nmos_registered false, metric 0) and after it came back empty. Senders and receivers say the same
on IS-04 and IS-05 (/active and /staged), also after a restart with a saved connection and in another
house format, and the video flow on disk is the one they name. A full state volume keeps the old routes.json.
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

BIN = sys.argv[1]
WEB = int(os.environ.get("NMOS_STATE_WEB_PORT", "18190"))
NMOS, REGISTRY = WEB + 2, WEB + 4
HERE = os.path.dirname(os.path.abspath(__file__))
OUTPUT_ID = "44444444-4444-4444-8444-444444444444"
ROUTE = {"mxl_domain_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "mxl_flow_id": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"}
work = tempfile.mkdtemp(prefix="replay-nmos-", dir="/dev/shm")
root = work + "/mxl"
failed = []


def http(path, port=WEB, method="GET", body=None):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
            return reply.status, reply.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode()
    except OSError:
        return 0, ""


def node(path):
    return json.loads(http("/x-nmos/node/v1.3/" + path, NMOS)[1])


def connection(path):
    return json.loads(http("/x-nmos/connection/v1.2/single/" + path, NMOS)[1])


def patch(path, body):
    return http(f"/x-nmos/connection/v1.2/single/{path}/staged", NMOS, "PATCH", dict(body, activation={"mode": "activate_immediate"}))[0]


def wait_for(check, seconds):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if check():
            return True
        time.sleep(0.1)
    return False


def expect(what, ok, detail=""):
    print(("ok      " if ok else "FAILED  ") + what + ("" if ok else f": {detail}"), flush=True)
    if not ok:
        failed.append(what)


def start_registry():
    return subprocess.Popen([sys.executable, HERE + "/registry_stub.py", str(REGISTRY), str(REGISTRY + 1), work + "/registry.log"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def start(log, video_format="192x108p50"):
    env = dict(os.environ, REPLAY_FORMAT=video_format, REPLAY_INPUTS="1", REPLAY_CHANNELS="1", REPLAY_BUFFER_HOURS="0.01",
               REPLAY_STORAGE_DIR=work + "/media", REPLAY_STATE_DIR=work + "/state", REPLAY_STORAGE_MIN_MBPS="0", MXL_DOMAIN_SCAN_PATH=root,
               MXL_OUTPUT_DOMAIN_DIR=root + "/replay", MXL_OUTPUT_DOMAIN_ID=OUTPUT_ID, MXL_CLEANUP_ON_EXIT="true", NMOS_ENABLE="true",
               NMOS_REGISTRY_ADDRESS="127.0.0.1", NMOS_REGISTRY_PORT=str(REGISTRY), NMOS_QUERY_PORT=str(REGISTRY + 1), NMOS_PORT=str(NMOS),
               NMOS_HOST_ADDRESS="192.0.2.10", NMOS_SEED="nmos-state", NMOS_TAGS='{"urn:x-example:site":["a","b"]}', WEB_PORT=str(WEB))
    return subprocess.Popen([BIN], env=env, stdout=log, stderr=log)


def stop(replay):
    replay.send_signal(signal.SIGTERM)
    return replay.wait(20)


def metric(name):
    for line in http("/metrics")[1].splitlines():
        if line.startswith("mxl_replay_" + name + " "):
            return float(line.split()[-1])
    return None


def ids():
    return {kind: sorted(item["id"] for item in node(kind)) for kind in ("devices", "sources", "flows", "senders", "receivers")} | {"node": node("self")["id"]}


def agree(when):
    """Every sender and receiver: IS-04 and IS-05 /active and /staged."""
    for sender in node("senders"):
        active, staged = (connection(f"senders/{sender['id']}/{name}") for name in ("active", "staged"))
        want = [{"mxl_domain_id": OUTPUT_ID, "mxl_flow_id": sender["flow_id"]}]
        expect(f"{when}: {sender['label']}", sender["subscription"]["active"] and active["master_enable"] and staged["master_enable"]
               and active["transport_params"] == want and staged["transport_params"] in (want, [{"mxl_domain_id": "auto", "mxl_flow_id": "auto"}]), f"{sender['subscription']}, {active}, {staged}")
    for receiver in node("receivers"):
        active, staged = (connection(f"receivers/{receiver['id']}/{name}") for name in ("active", "staged"))
        seen = receiver["subscription"]
        expect(f"{when}: {receiver['label']}", (seen["active"], seen["sender_id"]) == (active["master_enable"], active["sender_id"])
               and all(active[key] == staged[key] for key in ("master_enable", "sender_id"))
               and (not active["master_enable"] or active["transport_params"] == staged["transport_params"] == [ROUTE]), f"{seen}, {active}, {staged}")


def on_disk(when, raster, rate):
    flow = next(item for item in node("flows") if item["format"] == "urn:x-nmos:format:video")
    source = next(item for item in node("sources") if item["id"] == flow["source_id"])
    with open(f"{root}/replay/{flow['id']}.mxl-flow/flow_def.json") as text:
        disk = json.load(text)
    got = [(item["frame_width"], item["frame_height"], item["grain_rate"]["numerator"]) for item in (flow, disk)]
    expect(f"{when}: format of the video flow on IS-04 and on disk", got == [(*raster, rate)] * 2 and source["grain_rate"]["numerator"] == rate, got)


def main():
    os.makedirs(root)
    log = open(work + "/log.txt", "w")
    registry = None
    replay = start(log)
    try:
        wait_for(lambda: json.loads(http("/readyz")[1] or "{}").get("status") == "registering", 10)
        status, body = http("/readyz")
        expect("not ready before the first registration, with the reason", status == 503 and json.loads(body)["status"] == "registering", f"{status} {body}")
        registry = start_registry()
        expect("ready once registered", wait_for(lambda: http("/readyz")[0] == 200, 40), http("/readyz"))
        expect("nmos_registered true", json.loads(http("/readyz")[1]).get("nmos_registered") is True and metric("nmos_registered") == 1, http("/readyz"))

        registry.kill()
        registry.wait()
        expect("the metric goes to 0", wait_for(lambda: metric("nmos_registered") == 0, 10))
        status, body = http("/readyz")
        expect("stays ready while the registry is away", status == 200 and json.loads(body).get("nmos_registered") is False, f"{status} {body}")
        registry = start_registry()
        expect("registers again with an empty registry", wait_for(lambda: metric("nmos_registered") == 1, 40))

        tag = "urn:x-example:site"
        expect("NMOS_TAGS on node and device", node("self")["tags"].get(tag) == ["a", "b"] and node("devices")[0]["tags"].get(tag) == ["a", "b"])
        agree("start")
        on_disk("start", (192, 108), 50)
        for sender in node("senders"):
            before = connection(f"senders/{sender['id']}/active")["transport_params"]
            for value, enable in ((None, False), (None, True), ("auto", False), ("auto", True)):
                patch(f"senders/{sender['id']}", {"master_enable": enable, "transport_params": [{"mxl_domain_id": value, "mxl_flow_id": value}]})
                after = connection(f"senders/{sender['id']}/active")
                expect(f"{sender['label']}: {json.dumps(value)} is the flow it writes, master_enable {enable}",
                       (after["master_enable"], after["transport_params"]) == (enable, before), f"{before} -> {after}")
        receiver = next(item["id"] for item in node("receivers") if item["format"] == "urn:x-nmos:format:video")
        for enable in (True, False, True):
            patch(f"receivers/{receiver}", {"sender_id": None, "master_enable": enable, "transport_params": [ROUTE]})
            time.sleep(0.5)
            agree(f"receiver without a sender id, master_enable {enable}")

        env = dict(os.environ, REPLAY_FORMAT="192x108p50", REPLAY_INPUTS="1", REPLAY_CHANNELS="1", REPLAY_BUFFER_HOURS="0.01", WEB_PORT=str(WEB + 6),
                   REPLAY_STORAGE_DIR=work + "/media2", REPLAY_STATE_DIR=work + "/state2", REPLAY_STORAGE_MIN_MBPS="0", MXL_DOMAIN_SCAN_PATH=root,
                   NMOS_HOST_ADDRESS="192.0.2.10", NMOS_PORT=str(NMOS), NMOS_SEED="second")
        try:
            code = subprocess.run([BIN], env=env, stdout=log, stderr=log, timeout=10, check=False).returncode
        except subprocess.TimeoutExpired:
            code = "still running after 10 s"
        expect("a second instance on the same NMOS_PORT exits 75", code == 75, code)

        # The replacement of this instance, the other way round: it has the same domain and stops first.
        def files():
            return {name: os.stat(f"{root}/replay/{name}").st_ino for name in os.listdir(root + "/replay") if not name.startswith(".")}
        before = files()
        env |= dict(NMOS_PORT=str(NMOS + 6), NMOS_SEED="nmos-state", MXL_OUTPUT_DOMAIN_DIR=root + "/replay", MXL_OUTPUT_DOMAIN_ID=OUTPUT_ID,
                    MXL_CLEANUP_ON_EXIT="true")
        second = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
        expect("a second instance with the same domain is ready", wait_for(lambda: http("/readyz", port=WEB + 6)[0] == 200, 20))
        stop(second)
        expect("its stop leaves the domain of the running one", len(before) > 3 and os.path.isdir(root + "/replay") and files() == before, f"{before} -> {files()}")

        first = ids()
        expect("exit 143 after SIGTERM", stop(replay) == 143, replay.returncode)
        expect("the output domain is removed", not os.path.exists(root + "/replay"))
        replay = start(log)
        expect("ready again", wait_for(lambda: http("/readyz")[0] == 200, 40), http("/readyz"))
        again = ids()
        expect("the same ids after a restart", again == first, f"{first} -> {again}")
        agree("restart, connection from the state directory")

        stop(replay)
        replay = start(log, "320x180p25")
        wait_for(lambda: http("/readyz")[0] == 200, 40)
        agree("another house format")
        on_disk("another house format", (320, 180), 25)

        # A directory in the place of the temporary file: it cannot be written, as on a full volume.
        with open(work + "/state/routes.json") as text:
            before = text.read()
        os.mkdir(work + "/state/routes.json.tmp")
        patch(f"receivers/{receiver}", {"master_enable": False})
        time.sleep(0.5)
        with open(work + "/state/routes.json") as text:
            expect("routes.json is kept when the new one cannot be written", text.read() == before)
        stop(replay)
    finally:
        for process in (replay, registry):
            if process is not None and process.poll() is None:
                process.kill()
                process.wait()
        log.close()
    with open(work + "/log.txt") as text:
        lines = text.readlines()
    expect("the failed write is logged", any("state_write_failed" in line for line in lines))
    if failed:
        print("".join(lines[-20:]), file=sys.stderr)
        print(f"failed: {len(failed)}")
        return 1
    print("nmos state: ok")
    return 0


sys.exit(main())
