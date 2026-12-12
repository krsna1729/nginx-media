#!/usr/bin/env python3
"""Controlled receiver attribution must not blame an unknown or weak source."""
import copy
import csv
import errno
import importlib.util
from pathlib import Path
import os
import signal
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("receiver_capacity_control", HERE / "receiver_capacity_control.py")
control = importlib.util.module_from_spec(spec)
spec.loader.exec_module(control)


def peer(healthy=True, stalled=False):
    return {"source_full_rate": True, "source_offered_ratio": 1.0,
            "receiver_full_rate": healthy, "receiver_counters": {"stalled": int(stalled)}}


def result(stall=False):
    return {"status": "insufficient-evidence" if stall else "qualified",
            "recipe": {"protocol": "srt", "destinations": 2, "bitrate_bps": 8_000_000,
                       "packet_pacing": "constant", "receiver_stall_destination": "d0000" if stall else None},
            "destinations": {"d0000": peer(not stall, stall), "d0001": peer()}}


class Attribution(unittest.TestCase):
    def test_changed_receiver_with_full_rate_healthy_control_is_attributed(self):
        verdict = control.classify_pair(result(), result(True), "d0000")
        self.assertEqual(verdict["status"], "receiver-limited")
        self.assertEqual(verdict["affected_destination"], "d0000")

    def test_unqualified_baseline_and_weak_source_cannot_blame_receiver(self):
        normal, impaired = result(), result(True)
        normal["status"] = "insufficient-evidence"
        self.assertEqual(control.classify_pair(normal, impaired, "d0000")["status"],
                         "insufficient-evidence")
        impaired["destinations"]["d0000"]["source_offered_ratio"] = 0.5
        self.assertEqual(control.classify_pair(result(), impaired, "d0000")["status"],
                         "insufficient-evidence")
        impaired = result(True)
        impaired["destinations"]["d0001"]["source_full_rate"] = False
        self.assertEqual(control.classify_pair(result(), impaired, "d0000")["status"],
                         "insufficient-evidence")

    def test_cpu_pressure_without_receiver_fault_does_not_establish_cause(self):
        impaired = result(True)
        impaired["cpu_accounting"] = {"receiver_cpu_pct": 100.0}
        impaired["destinations"]["d0000"]["receiver_counters"]["stalled"] = 0
        self.assertEqual(control.classify_pair(result(), impaired, "d0000")["status"],
                         "insufficient-evidence")

    def test_different_load_or_placement_is_not_a_controlled_comparison(self):
        for change in ({"bitrate_bps": 4_000_000}, {"receiver_cpus": "12"}):
            impaired = copy.deepcopy(result(True))
            impaired["recipe"].update(change)
            with self.assertRaises(ValueError):
                control.classify_pair(result(), impaired, "d0000")

    def test_killed_controller_does_not_leave_workload_running(self):
        with tempfile.TemporaryDirectory() as directory:
            identity = Path(directory) / "child.pid"
            code = (
                f"import sys; sys.path.insert(0, {str(HERE)!r}); "
                "import receiver_capacity_control as control; "
                "import pathlib,subprocess,time; "
                "child=subprocess.Popen(['sleep','60'],preexec_fn=control.owner_binding()); "
                f"pathlib.Path({str(identity)!r}).write_text(str(child.pid)); time.sleep(60)")
            owner = subprocess.Popen([sys.executable, "-c", code])
            child = None
            try:
                deadline = time.monotonic() + 5
                while not identity.exists():
                    self.assertIsNone(owner.poll())
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(0.01)
                child = int(identity.read_text())
                owner.kill()
                owner.wait(timeout=5)
                while True:
                    try:
                        state = Path(f"/proc/{child}/stat").read_text().rsplit(")", 1)[1].split()[0]
                    except (FileNotFoundError, ProcessLookupError):  # reaped mid-read
                        break
                    if state == "Z":
                        break
                    self.assertLess(time.monotonic(), deadline, "controller's workload survived SIGKILL")
                    time.sleep(0.01)
            finally:
                if owner.poll() is None:
                    owner.kill()
                    owner.wait(timeout=5)
                if child is not None:
                    try:
                        os.kill(child, signal.SIGKILL)
                    except ProcessLookupError:
                        pass


class SrtMeasurement(unittest.TestCase):
    @unittest.skipUnless(all(shutil.which(tool) for tool in ("cc", "pkg-config", "ffmpeg")),
                         "requires the native SRT sink toolchain")
    def test_recovered_warmup_disconnect_does_not_hide_a_measured_disconnect(self):
        flags = subprocess.run(["pkg-config", "--cflags", "--libs", "srt"],
                               capture_output=True, text=True)
        if flags.returncode:
            self.skipTest("libsrt development files unavailable")
        protocols = subprocess.check_output(["ffmpeg", "-hide_banner", "-protocols"],
                                            text=True)
        if "srt" not in protocols.split():
            self.skipTest("FFmpeg has no SRT support")

        def wait_for(predicate):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if value := predicate():
                    return value
                time.sleep(0.02)
            self.fail("timed out waiting for the SRT receiver")

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary, ready, result = (root / name for name in ("sink", "ready", "result.csv"))
            snapshot, log = root / "result.csv.snapshot", root / "sink.log"
            subprocess.run(["cc", "-std=c2x", "-o", str(binary),
                            str(HERE / "srt_fanout_sink.c"), *shlex.split(flags.stdout)],
                           check=True, timeout=15)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                probe.bind(("127.0.0.1", 0))
                port = probe.getsockname()[1]
            send = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-re", "-f", "lavfi",
                    "-i", "color=size=16x16:rate=10", "-c:v", "mpeg2video", "-f", "mpegts",
                    f"srt://127.0.0.1:{port}?streamid=s=d0000"]
            with log.open("w") as output:
                receiver = subprocess.Popen([binary, str(port), "1", ready, result, "quality"],
                                            stderr=output)
            sender = None
            try:
                def read_snapshot(signo):
                    snapshot.unlink(missing_ok=True)
                    receiver.send_signal(signo)
                    wait_for(snapshot.is_file)
                    with snapshot.open(newline="") as file:
                        return next(csv.DictReader(file), None)

                # The sink has no listening-ready signal; its live socket is
                # checked before starting the first publisher.
                def listening():
                    try:
                        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
                            probe.bind(("127.0.0.1", port))
                    except OSError as error:
                        if error.errno == errno.EADDRINUSE:
                            return True
                        raise
                    return False

                wait_for(listening)
                sender = subprocess.Popen(send)
                wait_for(ready.is_file)
                sender.terminate()
                sender.wait(timeout=5)
                wait_for(lambda: "SRT transport error for d0000" in log.read_text())
                warmup_bytes = int(read_snapshot(signal.SIGUSR1)["bytes_received"])
                # An unrecovered connection fails at both measurement edges.
                for _ in range(2):
                    self.assertEqual(read_snapshot(signal.SIGUSR2)["transport_error"], "1")

                sender = subprocess.Popen(send)

                def received_after_reconnect():
                    return int(read_snapshot(signal.SIGUSR1)["bytes_received"]) > warmup_bytes

                wait_for(received_after_reconnect)
                self.assertEqual(read_snapshot(signal.SIGUSR2)["transport_error"], "0")
                sender.terminate()
                sender.wait(timeout=5)
                wait_for(lambda: log.read_text().count("SRT transport error for d0000") >= 2)
                self.assertEqual(read_snapshot(signal.SIGUSR2)["transport_error"], "1")
            finally:
                for process in (sender, receiver):
                    if process is not None and process.poll() is None:
                        process.kill()
                        process.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
