#!/usr/bin/env python3
"""MXL inputs: a source that stops, disappears or is made again, and flows that do not fit the house format.

usage: inputs.py <mxl-replay> <mxl-replay-flow-writer> <mxl-replay-flow-probe> [case ...]

Part 1: one camera (video and audio of one writer, connected by IS-05) in a 192x108p50 house, channel 1
live. Every case changes the source and measures how long after it is back the camera records again and
the channel shows the new picture and its audio. Limit: 3 s.
Part 2: a flow with another rate, raster or scan is refused with its reason; the camera records again
when the flow is made again in the house format.
Part 3: the picture is straight in every raster (MXL pads a v210 line to 128 bytes), in and out.
Part 4: 1080i25: field order through record, play, slow motion and jog.
Part 5: a source with a very short history is recorded as long as MXL gives out its grains, else refused.
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request

BIN, WRITER, PROBE = sys.argv[1:4]
ONLY = sys.argv[4:]
LIMIT_S = 3.0
WEB = int(os.environ.get("INPUTS_WEB_PORT", "18170"))
NMOS = WEB + 2
DOMAIN_ID = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
OTHER_ID = "cccccccc-cccc-4ccc-8ccc-cccccccccccc"
OUTPUT_ID = "44444444-4444-4444-8444-444444444444"
VIDEO = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"
AUDIO = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbb2"
OTHER_VIDEO = "dddddddd-dddd-4ddd-8ddd-dddddddddddd"
OLD_Y, NEW_Y = 200, 700

work = ""
root = source = other = output = ""
writers = []
failed = []
replay = None


def http(path, body=None, method="GET", port=WEB):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                     data=None if body is None else json.dumps(body).encode())
    with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=5) as reply:
        return reply.read().decode()


def make_domain(path, domain_id, history_ms=200):
    os.makedirs(path, exist_ok=True)
    with open(path + "/domain_def.json", "w") as out:
        json.dump({"id": domain_id, "label": "source"}, out)
    with open(path + "/options.json", "w") as out:
        out.write('{"urn:x-mxl:option:history_duration/v1.0":%d}' % (history_ms * 1000000))


def level(y):
    """A writer's audio level goes with its luma, so the sound shows which writer is heard."""
    return 25 if y == OLD_Y else 60


def write(*extra, y=OLD_Y, domain=None, flow=VIDEO, audio=AUDIO):
    args = [WRITER, "--domain", domain or source, "--flow", flow, "--y", str(y), "--audio-flow", audio, "--audio-percent", str(level(y)), *map(str, extra)]
    writers.append(subprocess.Popen(args))
    return writers[-1]


def end(writer, how=signal.SIGKILL):
    writer.send_signal(how)
    writer.wait()


def away(path):
    """Moves a directory out of the MXL root at once (open files stay readable, as after a delete)."""
    if os.path.exists(path):
        os.rename(path, f"{work}/trash/{time.time_ns()}")


def flows_away():
    for flow in (VIDEO, AUDIO):
        away(f"{source}/{flow}.mxl-flow")


def wait_for(check, seconds):
    start = time.monotonic()
    while time.monotonic() - start < seconds:
        if check():
            return time.monotonic() - start
        time.sleep(0.02)
    return None


def camera():
    return json.loads(http("/api/v1/status"))["cameras"][0]


def nmos():
    return json.loads(http("/api/v1/nmos"))


def route(kind="video"):
    return next(item["state"] for item in nmos()["receivers"] if item["kind"] == kind)


def metric(name, labels=""):
    return sum(float(line.rsplit(" ", 1)[1]) for line in http("/metrics").splitlines()
               if line.startswith("mxl_replay_" + name) and labels in line)


def senders():
    base = "/x-nmos/node/v1.3/senders"
    flows = {item["label"].rsplit(" ", 1)[1]: item["flow_id"] for item in json.loads(http(base, port=NMOS))}
    return flows["Video"], flows["Audio"]


def probe(*args):
    result = subprocess.run([PROBE, output, *map(str, args)], capture_output=True, text=True, check=False)
    return [line.split() for line in result.stdout.splitlines()] if result.returncode == 0 else []


def luma(x=96, y=40):
    """The newest output grain's luma at one point; the stored JPEG is 8 bit, so compare with near()."""
    lines = probe(senders()[0], 1, f"{x},{y}")
    return int(lines[0][2]) if lines else -1


def near(value, wanted, by=12):
    return abs(value - wanted) <= by


def sound():
    lines = probe(senders()[1])
    return float(lines[0][0]) if lines else 0.0


def patch(enable, domain_id=DOMAIN_ID, flow=VIDEO, kind="video"):
    receiver = next(item["id"] for item in nmos()["receivers"] if item["kind"] == kind)
    http(f"/x-nmos/connection/v1.2/single/receivers/{receiver}/staged", {
        "sender_id": None, "master_enable": enable, "activation": {"mode": "activate_immediate"},
        "transport_params": [{"mxl_domain_id": domain_id, "mxl_flow_id": flow}]}, "PATCH", NMOS)


def command(action, **body):
    http(f"/api/v1/channels/1/{action}", body, "POST")


def start(name, video_format, **extra):
    """A replay in its own directory, one camera and one channel."""
    global replay, work, root, source, other, output
    work = tempfile.mkdtemp(prefix=f"replay-inputs-{name}-", dir=os.environ.get("INPUTS_DIR", "/dev/shm"))
    root = work + "/mxl"
    # The other domain's directory name is the beginning of the source's.
    source, other, output = root + "/cam10", root + "/cam1", root + "/replay"
    os.makedirs(work + "/trash")
    make_domain(source, DOMAIN_ID)
    env = dict(os.environ, REPLAY_FORMAT=video_format, REPLAY_INPUTS="1", REPLAY_CHANNELS="1", REPLAY_BUFFER_HOURS="0.01",
               REPLAY_STORAGE_DIR=work + "/media", REPLAY_STATE_DIR=work + "/state", REPLAY_STORAGE_MIN_MBPS="0", CH1_MOTION="repeat",
               WEB_PORT=str(WEB), NMOS_PORT=str(NMOS), NMOS_SEED="inputs", MXL_DOMAIN_SCAN_PATH=root, MXL_OUTPUT_DOMAIN_DIR=output,
               MXL_OUTPUT_DOMAIN_ID=OUTPUT_ID, MXL_HISTORY_DURATION="200000000", HOST_ID="inputs", NMOS_HOST_ADDRESS="192.0.2.10", **extra)
    env.pop("NMOS_REGISTRY_ADDRESS", None)
    with open(work + "/log.txt", "w") as log:
        replay = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)

    def ready():
        try:
            return http("/readyz")
        except OSError:
            return False
    if wait_for(ready, 15) is None:
        raise SystemExit("the replay did not start:\n" + open(work + "/log.txt").read())
    patch(True)
    patch(True, flow=AUDIO, kind="audio")


def stop():
    stop_writers()
    replay.send_signal(signal.SIGTERM)
    code = replay.wait(20)
    if code != 143:
        failed.append(f"exit code {code} after SIGTERM")


def stop_writers():
    for writer in writers:
        if writer.poll() is None:
            writer.send_signal(signal.SIGCONT)
            end(writer)
    writers.clear()


def reset():
    stop_writers()
    for path in (source, other, root + "/cam2", root + "/cam3", work + "/next"):
        away(path)
    make_domain(source, DOMAIN_ID)
    patch(False)
    patch(True)
    patch(True, flow=AUDIO, kind="audio")


def expect(what, ok, detail=""):
    print(f"{what}: {'ok' if ok else 'FAILED'}{', ' if detail else ''}{detail}", flush=True)
    if not ok:
        failed.append(what)


def wanted(name):
    return not ONLY or name in ONLY


# Part 1. Each case gets the running writer (OLD_Y) and returns once the source is back, with its luma.
def gone(seconds):
    """While the source is away the camera says that it does not record, the channel is silent and keeps the last picture."""
    time.sleep(2)
    if camera()["recording"] or sound() > 0.05:
        raise AssertionError(f"the source is away for 2 s: recording {camera()['recording']}, sound {sound()}")
    time.sleep(seconds - 2)
    if not near(luma(), OLD_Y):
        raise AssertionError(f"the last picture is not kept: luma {luma()} after {seconds} s")


def paused(writer):
    writer.send_signal(signal.SIGSTOP)
    gone(5)
    writer.send_signal(signal.SIGCONT)
    return OLD_Y


def deleted(writer):
    end(writer, signal.SIGTERM)
    flows_away()
    gone(5)
    write(y=NEW_Y)
    return NEW_Y


def replaced(writer):
    end(writer)
    flows_away()
    write(y=NEW_Y)
    return NEW_Y


def replaced_after_invalid(writer):
    """The last grains of the old flow are invalid (flag set, no slices)."""
    end(writer)
    flows_away()
    last = write("--valid-grains", 50)
    time.sleep(2)
    return replaced(last)


def killed(writer):
    end(writer)
    gone(5)
    write(y=NEW_Y)
    return NEW_Y


def domain_gone(writer, seconds=5):
    end(writer)
    away(source)
    gone(seconds)
    make_domain(source, DOMAIN_ID)
    write(y=NEW_Y)
    return NEW_Y


def domain_gone_long(writer):
    return domain_gone(writer, 10)


def renamed(writer):
    """As a mirror is made again: the new flow runs before it is moved into place."""
    make_domain(work + "/next", OTHER_ID)
    write(y=NEW_Y, domain=work + "/next")
    time.sleep(0.5)
    end(writer)
    flows_away()
    for flow in (VIDEO, AUDIO):
        os.rename(f"{work}/next/{flow}.mxl-flow", f"{source}/{flow}.mxl-flow")
    return NEW_Y


def same_activation(writer):
    luma_now = replaced(writer)
    patch(True)
    return luma_now


def off_on(writer):
    patch(False)
    if wait_for(lambda: not camera()["recording"], 2) is None:
        raise AssertionError("master_enable false does not stop the recording")
    gone(2)
    patch(True)
    return OLD_Y


def other_domain(writer):
    make_domain(other, OTHER_ID)
    write(y=NEW_Y, domain=other, flow=OTHER_VIDEO, audio=AUDIO)
    time.sleep(0.5)
    patch(True, OTHER_ID, OTHER_VIDEO)
    patch(True, OTHER_ID, AUDIO, "audio")
    return NEW_Y


def same_domain_id(writer):
    """Three domains with one id (a mirror and its origin): only one has the flow, not the first in any order."""
    end(writer)
    flows_away()
    make_domain(root + "/cam2", DOMAIN_ID)
    write(y=NEW_Y, domain=root + "/cam2")
    make_domain(root + "/cam3", DOMAIN_ID)
    return NEW_Y


def dead_copy(writer):
    """The writer moves to another domain with the same id and leaves its old flow (killed, files left)."""
    make_domain(root + "/cam2", DOMAIN_ID)
    end(writer)
    write(y=NEW_Y, domain=root + "/cam2")
    return NEW_Y


def dead_copy_back(writer):
    """The other direction: from the second domain back to the first one."""
    dead_copy(writer)
    if wait_for(lambda: near(luma(), NEW_Y), 8) is None:
        raise AssertionError("the first move did not work")
    end(writers[-1])
    write(y=OLD_Y)
    return OLD_Y


def dead_both(writer):
    """Dead files in both domains: the replay does not go back and forth, and takes the one that comes back."""
    make_domain(root + "/cam2", DOMAIN_ID)
    copy = write(y=NEW_Y, domain=root + "/cam2")
    time.sleep(0.5)
    end(copy)
    end(writer)
    moves = open(work + "/log.txt").read().count("input_flow_moved")
    gone(4)
    if open(work + "/log.txt").read().count("input_flow_moved") != moves:
        raise AssertionError("moved to a dead flow")
    write(y=NEW_Y, domain=root + "/cam2")
    return NEW_Y


def broken_copy(writer):
    """The old flow is a directory without files, the live one is in the other domain."""
    make_domain(root + "/cam2", DOMAIN_ID)
    end(writer)
    flows_away()
    for flow in (VIDEO, AUDIO):
        os.mkdir(f"{source}/{flow}.mxl-flow")
    write(y=NEW_Y, domain=root + "/cam2")
    return NEW_Y


def copy(flow):
    """Replaces a flow's files by a copy that nobody writes."""
    kept = f"{work}/trash/{time.time_ns()}"
    shutil.copytree(f"{source}/{flow}.mxl-flow", kept)
    away(f"{source}/{flow}.mxl-flow")
    os.rename(kept, f"{source}/{flow}.mxl-flow")


def few_opens(kind):
    """Copied files are invalid at every read: they are opened again every 2 s, not at every try."""
    labels = f'kind="{kind}"'
    before = metric("input_flow_opens_total", labels)
    time.sleep(4)
    opens = metric("input_flow_opens_total", labels) - before
    if not 1 <= opens <= 3:
        raise AssertionError(f"copied {kind} files opened {opens:.0f} times in 4 s")


def copied(writer):
    """Another tool copied the flow's files; then a writer makes the flow again."""
    end(writer)
    copy(VIDEO)
    copy(AUDIO)
    few_opens("video")
    gone(2)
    flows_away()
    write(y=NEW_Y)
    if wait_for(lambda: near(luma(), NEW_Y), 1) is None:
        raise AssertionError("a new flow is not taken at once")
    return NEW_Y


def copied_audio(writer):
    """The same for the audio flow only: the picture goes on."""
    end(writer)
    copy(AUDIO)
    writer = write(y=NEW_Y, audio=OTHER_VIDEO)
    few_opens("audio")
    if not camera()["recording"]:
        raise AssertionError("the picture stopped")
    end(writer)
    write(y=NEW_Y)
    return NEW_Y


def copied_and_live(writer):
    """Copied files in the first domain, the live flow in the other one with the same id."""
    make_domain(root + "/cam2", DOMAIN_ID)
    end(writer)
    copy(VIDEO)
    copy(AUDIO)
    write(y=NEW_Y, domain=root + "/cam2")
    return NEW_Y


CASES = [paused, deleted, replaced, replaced_after_invalid, killed, domain_gone, domain_gone_long, renamed, same_activation, off_on,
         other_domain, same_domain_id, dead_copy, dead_copy_back, dead_both, broken_copy, copied, copied_audio, copied_and_live]


def sources():
    start("sources", "192x108p50")
    for case in CASES:
        if not wanted(case.__name__):
            continue
        reset()
        writer = write()
        try:
            if wait_for(lambda: camera()["recording"] and near(luma(), OLD_Y) and sound() > 0.2, 10) is None:
                raise AssertionError(f"not recorded before the case, luma {luma()}, sound {sound()}")
            want = case(writer)
            recorded = metric("record_frames_total")
            picture = wait_for(lambda: metric("record_frames_total") > recorded + 5 and near(luma(), want), 12)
            if picture is None or picture > LIMIT_S:
                raise AssertionError(f"picture back after {picture or 'more than 12'} s, video {route()}, luma {luma()}")
            audio = wait_for(lambda: route("audio") == "running" and abs(sound() - level(want) / 100) < 0.05, LIMIT_S)
            if audio is None:
                raise AssertionError(f"audio not back, {route('audio')}")
            expect(case.__name__, camera()["recording"] and route() == "running", f"picture {picture:.1f} s, audio {picture + audio:.1f} s")
        except AssertionError as problem:
            expect(case.__name__, False, str(problem))
    if wanted("invalid_grains"):
        reset()
        write("--invalid-every", 2)
        wait_for(lambda: near(luma(), OLD_Y), LIMIT_S)
        before, missing = metric("record_frames_total"), metric("input_missing_samples_total")
        values = set()
        until = time.monotonic() + 4
        while time.monotonic() < until:
            values.add(luma())
        frames = metric("record_frames_total") - before
        missing = metric("input_missing_samples_total") - missing
        expect("invalid_grains: the audio skipped with the pictures is counted", 80 * 960 <= missing <= 120 * 960, f"{missing:.0f} samples in 4 s")
        expect("invalid_grains", all(near(value, OLD_Y) for value in values) and 80 <= frames <= 120, f"luma {sorted(values)}, {frames:.0f} frames in 4 s")
    stop()


# Part 2: (writer options, reason) in a progressive house.
REFUSED = {"rate_25": (("--rate", 25), "rate"), "rate_100": (("--rate", 100), "rate"), "rate_5994": (("--rate", 60000, "--den", 1001), "rate"),
           "raster_small": (("--width", 96, "--height", 54), "raster"), "raster_large": (("--width", 384, "--height", 216), "raster"),
           "interlaced": (("--rate", 25, "--interlace", "tff"), "interlaced")}


def formats():
    start("formats", "192x108p50")
    for name, (options, reason) in REFUSED.items():
        if not wanted(name):
            continue
        reset()
        writer = write()
        wait_for(lambda: near(luma(), OLD_Y), 10)
        # Replaced at once by a flow that does not fit.
        end(writer)
        flows_away()
        refused = metric("record_unsupported_total", f'reason="{reason}"')
        wrong = write(*options, y=NEW_Y)
        time.sleep(2.5)
        frames = metric("record_frames_total")
        time.sleep(1)
        frames = metric("record_frames_total") - frames
        state, counted, cam = route(), metric("record_unsupported_total", f'reason="{reason}"') - refused, camera()
        end(wrong)
        flows_away()
        write(y=NEW_Y)
        back = wait_for(lambda: camera()["recording"] and near(luma(), NEW_Y), LIMIT_S)
        expect(name, state == "unsupported" and counted == 1 and not cam["recording"] and frames == 0 and back is not None,
               f"state {state}, refused {counted:.0f}, recorded {frames:.0f} in 1 s, back after {'never' if back is None else f'{back:.1f} s'}")
    stop()


# Part 3
def raster(name, width, height):
    start(name, f"{width}x{height}p50")
    write("--width", width, "--height", height, "--y2", NEW_Y)
    points = [(x, y) for y in (0, height // 2, height - 1) for x in (width // 2 - 24, width // 2 + 24)]
    ok = wait_for(lambda: near(luma(*points[0]), OLD_Y), 5) is not None
    values = [luma(*point) for point in points]
    expect(name, ok and all(near(value, want) for value, want in zip(values, [OLD_Y, NEW_Y] * 3)), f"luma left, right of the middle, top to bottom: {values}")
    stop()


# Part 4
def fields(count):
    """(output frame, source frame number of the top field, of the bottom field), modulo 20."""
    lines = probe(senders()[0], count, "960,100", "960,439")
    out = []
    for first, second in zip(lines, lines[1:]):
        if int(first[0]) % 2 == 0:
            values = [[(int(v) - base) / 16 for v in line[2:]] for line, base in ((first, 200), (second, 600))]
            out.append((int(first[0]) // 2, *[round(v[0]) if max(abs(x - round(v[0])) for x in v) < 0.4 else None for v in values]))
    return out


def steps(rows):
    return [(b - a) % 20 for (_, a, _), (_, b, _) in zip(rows, rows[1:]) if a is not None and b is not None]


def interlaced():
    start("interlaced", "1080i25")
    writer = write("--width", 1920, "--height", 1080, "--rate", 25, "--interlace", "tff", "--counter", 1)
    wait_for(lambda: camera()["recording"], 10)
    time.sleep(6)

    def check(what, step, rows):
        good = len(rows) > 5 and all(top is not None and top == bottom for _, top, bottom in rows)
        expect(f"interlaced {what}", good and step(steps(rows)), f"source frames {[(top, bottom) for _, top, bottom in rows][:14]}")

    check("live", lambda s: all(v == 1 for v in s), fields(60))
    command("position", seconds=-4)
    time.sleep(0.5)
    check("paused", lambda s: all(v == 0 for v in s), fields(20))
    before = fields(4)[0][1]
    command("position", frames=1)
    time.sleep(0.3)
    rows = fields(14)
    check("jog by one frame", lambda s: all(v == 0 for v in s) and rows[0][1] == (before + 1) % 20, rows)
    command("speed", speed=1)
    command("transport", command="play")
    time.sleep(0.5)
    check("play at 100 %", lambda s: all(v == 1 for v in s), fields(40))
    command("transport", command="pause")
    command("position", seconds=-2)
    command("speed", speed=0.5)
    command("transport", command="play")
    time.sleep(0.6)
    check("play at 50 %, repeat", lambda s: set(s) == {0, 1} and abs(sum(s) - len(s) / 2) <= 1, fields(40))
    command("transport", command="pause")
    command("speed", speed=-0.5)
    command("transport", command="play")
    time.sleep(0.6)
    check("play at -50 %, repeat", lambda s: set(s) == {0, 19}, fields(30))
    command("transport", command="live")
    # Made again with the bottom field first: refused. A progressive flow at the frame rate: recorded.
    end(writer)
    flows_away()
    wrong = write("--width", 1920, "--height", 1080, "--rate", 25, "--interlace", "bff")
    time.sleep(2.5)
    expect("interlaced bff refused", route() == "unsupported" and metric("record_unsupported_total", 'reason="interlaced_bff"') == 1, route())
    end(wrong)
    flows_away()
    progressive = write("--width", 1920, "--height", 1080, "--rate", 50)
    time.sleep(2.5)
    expect("interlaced house, 50p refused", route() == "unsupported" and metric("record_unsupported_total", 'reason="rate"') == 1, route())
    end(progressive)
    flows_away()
    write("--width", 1920, "--height", 1080, "--rate", 25, y=NEW_Y)
    back = wait_for(lambda: camera()["recording"] and near(luma(960, 100), NEW_Y), LIMIT_S)
    expect("interlaced house, 25p recorded", back is not None, "never" if back is None else f"after {back:.1f} s")
    stop()


# Part 5
def history(name, video_format, grain_ms, recorded, refused, *options):
    """Histories of `recorded` grains are recorded without a gap, one of `refused` grains gives its reason."""
    start(name, video_format)
    for grains in (*recorded, refused, 10):
        reset()
        make_domain(source, DOMAIN_ID, grains * grain_ms)
        reasons = metric("record_unsupported_total", 'reason="history_too_short"')
        write(*options)
        if grains == refused:
            ok = wait_for(lambda: route() == "unsupported", 5) is not None
            reasons = metric("record_unsupported_total", 'reason="history_too_short"') - reasons
            time.sleep(1)
            expect(f"{name} {grains} grains", ok and reasons == 1 and not camera()["recording"], f"state {route()}, refused {reasons:.0f}")
            continue
        wait_for(lambda: camera()["recording"] and route("audio") == "running", 5)
        time.sleep(1)
        frames, dropped = metric("record_frames_total"), metric("record_dropped_total")
        time.sleep(4)
        frames, dropped = metric("record_frames_total") - frames, metric("record_dropped_total") - dropped
        rate = 25 if "i25" in video_format else 50
        expect(f"{name} {grains} grains", abs(frames - 4 * rate) <= rate / 5 and dropped <= 2 and near(luma(), OLD_Y) and sound() > 0.2,
               f"state {route()}, {frames:.0f} frames in 4 s, {dropped:.0f} dropped, sound {sound():.2f}")
    stop()


try:
    if not ONLY or any(wanted(name) for name in [case.__name__ for case in CASES] + ["invalid_grains"]):
        sources()
    if not ONLY or any(wanted(name) for name in REFUSED):
        formats()
    if wanted("raster_720"):
        raster("raster_720", 1280, 720)
    if wanted("interlaced"):
        interlaced()
    if wanted("history"):
        history("history", "192x108p50", 20, (2, 3, 4), 1)
    if wanted("history_interlaced"):
        history("history_interlaced", "1080i25", 20, (3, 4, 6), 2, "--width", 1920, "--height", 1080, "--rate", 25, "--interlace", "tff")
finally:
    stop_writers()
    if replay is not None and replay.poll() is None:
        replay.kill()
if failed:
    print("failed: " + ", ".join(failed))
    sys.exit(1)
print("inputs: ok")
