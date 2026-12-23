"""Private daemon, a dropped-reply proxy and in-process service fixtures."""

import json
import os
import socket
import stat
import subprocess
import time
from pathlib import Path

JOURNAL = Path("operations")
COMMANDS = []
STATUS = []
RADIO = {"playing": True, "paused": False}


def timer_call(wire):
    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(0.8)
        peer.connect("timer.sock")
        peer.sendall(wire)
        return peer.makefile("rb").readline(8192)


def timers():
    response = timer_call(b'{"v":1,"id":1,"cmd":"status","args":{}}\n')
    return json.loads(response)["data"]["timers"]


def proxy(peer, scenario, tool):
    peer.settimeout(1.0)
    wire = peer.makefile("rb").readline(8192)
    if not wire:  # connection abandoned before final dispatch
        return
    request = json.loads(wire)
    cmd = request["cmd"]
    if cmd not in ("status", "next"):
        receipt = JOURNAL.read_bytes()
        assert receipt and len(receipt) % 160 == 0 and b"fifteen" not in receipt
        assert stat.S_IMODE(JOURNAL.stat().st_mode) == 0o600
        COMMANDS.append(cmd)
    if tool.endswith("_radio"):
        if cmd != "status":
            assert cmd == tool.split("_")[0]
            RADIO.update(playing=cmd == "resume", paused=cmd == "pause")
        data = RADIO
    elif STATUS:
        assert cmd == "status"
        data = {"timers": STATUS}
    else:
        result = timer_call(wire)
        assert json.loads(result)["ok"]
        if cmd == "add":
            assert request["args"]["seconds"] == 900
            if scenario == "corrected":
                return  # the daemon committed the change, but the caller sees EOF
            if scenario == "late":
                time.sleep(0.12)
            if scenario == "mismatch":
                result = b'{"v":1,"id":1,"ok":true,"data":{"id":9988}}\n'
        peer.sendall(result)
        return
    reply = {"v": 1, "id": request["id"], "ok": True, "data": data}
    peer.sendall((json.dumps(reply) + "\n").encode())


def run(scenario, tool="start_timer", key=None):
    COMMANDS.clear()
    with subprocess.Popen(["./actions", scenario, tool, key or scenario + "_" + tool]) as proc:
        try:
            deadline = time.monotonic() + 6
            while proc.poll() is None:
                assert time.monotonic() < deadline, scenario
                try:
                    client, _ = listener.accept()
                except socket.timeout:
                    continue
                with client:
                    proxy(client, scenario, tool)
            assert proc.returncode == 0, (scenario, tool, proc.returncode)
        finally:
            if proc.poll() is None:
                proc.kill()
    if scenario not in ("ok", "corrected", "late", "mismatch"):
        assert not COMMANDS, (scenario, COMMANDS)


def check():
    run("home_policy")
    run("early_ack", "timers")
    run("stale_turn")
    run("stale_clock")
    run("marker_first", "timers")
    run("missing_prefix", "timers")
    for case in ("missing_ack", "negated_ack", "stale_ack", "delayed_suffix",
                 "untimed_ack", "overlapping_turns"):
        run(case)
    for case in ("out_of_range", "conflict", "ambiguous", "withdrawn", "multiple",
                 "example", "fraction", "unlisted", "invalid_amount", "units", "unsure",
                 "revoke", "abort"):
        run(case)
    run("specific", "cancel_timer")
    run("schedule", "start_alarm")
    run("wrong_action", "pause_radio")
    run("conflicting_radio", "pause_radio")
    run("unlisted_light", "light_on")
    run("modifier", "light_on")
    run("modifier", "start_timer")
    assert not JOURNAL.exists() and not timers()
    run("preflight")
    assert not timers()
    run("corrected", key="corrected")
    assert COMMANDS == ["add"]
    run("replay", key="corrected")
    run("different", key="corrected")
    rows = timers()
    assert len(rows) == 1 and 890 <= rows[0]["seconds_remaining"] <= 900
    run("ok", "cancel_timer")
    assert COMMANDS == ["cancel"] and not timers()
    run("ok", "start_alarm")
    assert COMMANDS == ["add_alarm"]
    alarm, = timers()
    assert alarm["kind"] == "alarm" and alarm["hour"] == 19 and alarm["minute"] == 30
    assert alarm["repeat_days"] == 0 and alarm["seconds_remaining"] > 18 * 3600
    run("ok", "cancel_alarm")
    assert COMMANDS == ["cancel"] and not timers()

    base = {"id": 9, "kind": "countdown", "state": "pending", "repeat_days": 0,
            "seconds_remaining": 30, "hour": -1, "minute": -1, "label": ""}
    for i, extra in enumerate(({"id": 7}, {"id": 7, "state": "ringing"},
                               {"kind": "alarm", "hour": 8, "minute": 30}, {"id": 7, "kind": None},
                               {"id": 7, "state": "unknown"})):
        STATUS[:] = [base, dict(base, **extra)]
        run("deny", "cancel_timer", f"ambiguous_{i}")
    STATUS[:] = [dict(base, kind="alarm", hour=8, minute=30, repeat_days=31)]
    run("deny", "cancel_alarm")
    STATUS[:] = [dict(base, kind="alarm")]
    run("deny", "cancel_alarm", "missing_time")
    STATUS[:] = [dict(base, seconds_remaining=604801)]
    run("deny", "cancel_timer", "too_long")
    STATUS.clear()
    for operation in ("pause", "resume", "stop"):
        run("ok", operation + "_radio")
        assert COMMANDS == [operation]
    run("deny", "resume_radio")
    run("ok", "light_on")
    assert Path("lamp").exists()
    run("already", "light_on", "satisfied")
    run("ok", "light_off")
    run("changed", "light_on", "satisfied")
    run("reassigned", "light_on")
    assert not Path("lamp").exists()

    run("late")
    assert COMMANDS == ["add"] and len(timers()) == 1
    run("mismatch")
    assert COMMANDS == ["add"] and len(timers()) == 2
    with JOURNAL.open("ab") as stream:
        stream.write(b"partial")
    run("broken")
    assert len(timers()) == 2
    print("agentd corrected and replayed writes, real isolated timerd, radio and light fixtures: ok")


if __name__ == "__main__":
    os.environ.update(TZ="UTC0", LE_TIMEZONE_CONFIG="./no-config")
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind("test.sock")
        listener.listen(4)
        listener.settimeout(0.02)
        with subprocess.Popen([
            "./timerd", "--foreground", "--quiet", "--socket", "timer.sock",
            "--state", "./timers", "--audio-socket", "./no-audio", "--tts-socket",
            "./no-tts", "--led-socket", "./no-led", "--sunrise-state", "./sunrise",
        ]) as daemon:
            try:
                for _ in range(200):
                    if Path("timer.sock").is_socket():
                        break
                    time.sleep(0.01)
                assert daemon.poll() is None and Path("timer.sock").is_socket()
                check()
            finally:
                daemon.terminate()
                try:
                    daemon.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    daemon.kill()
