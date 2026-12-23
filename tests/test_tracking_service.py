"""Exercise the local Dot launcher against isolated sockets and fake init scripts."""
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import unittest

SERVICE = Path(__file__).resolve().parents[1] / "tools/micd/service"


def bind(path):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.bind(str(path))


def fake_init(name, action):
    pidfile = Path(f"var/run/libreecho-{name}.pid")
    pid = pidfile.read_text() if action == "stop" else str(os.getpid())
    exe = Path(f"proc/{pid}/exe")
    endpoint = Path("run/libreecho") / {"micd": "mic.sock", "waked": "wakeword.sock",
                                       "ledd": "led.sock"}[name]
    if action == "status":
        return int(not pidfile.exists())
    daemon = os.environ.get("DAEMON", f"{Path.cwd()}/usr/local/sbin/libreecho-{name}")
    local = daemon == f"{Path.cwd()}/libreecho-{name}"
    with open("calls", "a") as log:
        print(name, action, "local" if local else "stock", file=log)
        if name == "ledd" and action == "start":
            print("ledd args", os.environ.get("ARGS", "init defaults"), file=log)
    if action == "stop":
        assert os.readlink(exe) == daemon
        endpoint.unlink()
        exe.unlink()
        pidfile.unlink()
        if local and name == "micd":
            Path(Path("private").read_text()).unlink()
        return 0
    assert action == "start"
    if local and name == "micd":
        assert not Path("run/libreecho/wakeword.sock").exists()
        flags = os.environ["ARGS"].split()
        assert flags[:-1] == ["--foreground", "--socket", str(endpoint.absolute()),
                              "--tracking-socket"]
        if Path("fail-mic").exists():
            return 1
        Path("private").write_text(flags[-1])
        bind(flags[-1])
    if name == "waked":
        assert Path("run/libreecho/mic.sock").is_socket()
    exe.parent.mkdir(parents=True, exist_ok=True)
    exe.symlink_to(daemon)
    pidfile.write_text(pid)
    bind(endpoint)
    return 0


class TrackingService(unittest.TestCase):
    def exercise(self, fail_mic=False, interrupted=False):
        with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
            root = Path(tmp).resolve()
            for name in ("var/run", "etc/init.d", "etc/libreecho", "run/libreecho",
                         "usr/local/share/libreecho", "models", "runtime", "sbin"):
                (root/name).mkdir(parents=True)
            (root/"etc/libreecho/target").write_text("target_id=biscuit\n")
            (root/"usr/local/share/libreecho/ui-manifest.txt").write_text(
                "source_commit=4f4026689c78df305fc32c9a67ac84bd551c3f40\n")
            (root/"pcm").write_text("closed\n")
            bind(root/"run/libreecho/audio.sock")
            for name in ("run", "restore-stock"):
                script = (SERVICE/name).read_text()
                script = script.replace("models=/run/libreecho/features/wakeword/root/usr/local/share/libreecho/openwakeword",
                                        "models=$base/models")
                script = script.replace("pcm=/proc/asound/card0/pcm24c/sub0/status", "pcm=$base/pcm")
                for prefix in ("/usr/local/", "/etc/", "/var/run/", "/run/libreecho/", "/proc/", "/sbin/tinycap"):
                    script = script.replace(prefix, str(root) + prefix)
                # Fake daemons leave sockets and proc entries, but no process.
                for daemon in ("mic", "led"):
                    script = script.replace(f'kill -0 "${daemon}"', f'test -S "${daemon}_sock"')
                (root/("launch" if name == "run" else name)).write_text(script)
            def executable(name, body):
                path = root/name
                path.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
                path.chmod(0o700)
            for name in ("libreecho-micd", "libreecho-ledd", "libreecho-waked",
                         "sbin/tinycap", "sha256sum"):
                executable(name, "exit 0")
            executable("setsid", 'exec "$@"')
            executable("libreecho-ringd", 'exec python3 "$FAKE" ring "$2"')
            executable("runtime/ld-musl-armhf.so.1",
                       'test "$3" = "$PWD/libreecho-waked" && test -S "${11}" && test "${12}" = --priority || exit 2\necho wake >>calls')
            env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}", FAKE=str(Path(__file__).resolve()))
            for name in ("micd", "waked", "ledd"):
                command = f"etc/init.d/libreecho-{name}.init"
                executable(command, f'cd "{root}"\nexec python3 "$FAKE" {name} "$1"')
                if interrupted and name == "waked":
                    continue
                initial = env
                if interrupted and name == "micd":
                    initial = dict(env, DAEMON=str(root/"libreecho-micd"),
                                   ARGS=f"--foreground --socket {root}/run/libreecho/mic.sock "
                                        f"--tracking-socket {root}/stale.sock")
                if interrupted and name == "ledd":
                    # A previous launcher left a local LED daemon using boot defaults.
                    initial = dict(env, DAEMON=str(root/"libreecho-ledd"))
                subprocess.run([str(root/command), "start"], env=initial, timeout=3, check=True)
            (root/"calls").write_text("")
            if fail_mic:
                (root/"fail-mic").touch()
            result = subprocess.run(["sh", "launch"], cwd=root, env=env, timeout=10, capture_output=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(b"Stock handoff complete", result.stdout)
            calls = (root/"calls").read_text().splitlines()
            expected = []
            if interrupted:
                self.assertFalse((root/"stale.sock").exists())
                expected.extend(["micd stop local", "micd start stock", "waked start stock"])
            expected.extend(["ledd stop local" if interrupted else "ledd stop stock",
                             "ledd start local",
                             f"ledd args --foreground --socket {root}/run/libreecho/led.sock",
                             "waked stop stock", "micd stop stock", "micd start local"])
            if not fail_mic:
                expected.append("wake")
            expected.extend(["ledd stop local", "ledd start stock", "ledd args init defaults"])
            if not fail_mic:
                expected.append("micd stop local")
            expected.extend(["micd start stock", "waked start stock"])
            self.assertEqual(calls, expected, (calls, result.stderr))
            self.assertFalse((root/"run/libreecho/startup-ready").exists())
            for name in ("mic", "wakeword", "led"):
                self.assertTrue((root/f"run/libreecho/{name}.sock").is_socket())

    def test_listener_exit(self):
        self.exercise()

    def test_microphone_start_failure(self):
        self.exercise(fail_mic=True)

    def test_recover_interrupted_handoff(self):
        self.exercise(interrupted=True)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "ring":
        bind(sys.argv[2])
        signal.alarm(8)
        signal.pause()
    elif len(sys.argv) == 3:
        sys.exit(fake_init(*sys.argv[1:]))
    else:
        unittest.main()
