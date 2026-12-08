#!/usr/bin/env python3
"""RTMP play reports StreamNotFound on a replica and Start on the owner."""

from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile

from routed_admission_nginx import NGINX, ROOT, RTMP, accepted_by, amf_string
from routed_sources_nginx import await_condition, fnv, free_port


def play(port, owner_pid, name, owner, advisory=False):
    for _ in range(64):
        client = RTMP(port)
        try:
            if accepted_by(client, owner_pid, port) != owner:
                continue
            client.command("connect", 1, b"\x03\x00\x03app" + amf_string("live") + b"\x00\x00\x09")
            client.command("createStream", 2, b"\x05")
            if advisory:
                client.command("FCSubscribe", 3, b"\x05" + amf_string(name))
                client.command("_checkbw", 4, b"\x05")
            client.command("play", 0, b"\x05" + amf_string(name), stream=1)
            while True:
                message = client.message()
                if b"NetStream.Play.StreamNotFound" in message:
                    assert message.startswith(amf_string("onStatus"))
                    assert amf_string("error") in message
                    return "not found"
                if b"NetStream.Play.Reset" in message and not owner:
                    raise AssertionError("replica sent Play.Reset before rejecting play")
                if b"NetStream.Play.Start" in message:
                    assert message.startswith(amf_string("onStatus"))
                    return "start"
        finally:
            client.close()
    raise AssertionError(f"could not reach {'owner' if owner else 'replica'}")


def main():
    (ROOT / ".build").mkdir(exist_ok=True)
    run = tempfile.TemporaryDirectory(prefix="rtmp-play-owner-", dir=ROOT / ".build")
    path = Path(run.name)
    (path / "logs").mkdir()
    port = free_port(socket.SOCK_STREAM)
    http_port = free_port(socket.SOCK_STREAM)
    while http_port == port:
        http_port = free_port(socket.SOCK_STREAM)
    user = "user root root;" if os.getuid() == 0 else ""
    (path / "nginx.conf").write_text(f"""{user}
worker_processes 2;
master_process on;
daemon off;
error_log logs/error.log info;
media_ingest_secret {path}/ingest.secret;
media_rtmp_listen 127.0.0.1:{port};
events {{ worker_connections 128; }}
http {{ server {{ listen 127.0.0.1:{http_port}; location /media/api/ {{ media_api; }} }} }}
""")

    def request(conn, method, suffix, body=None):
        conn.request(method, "/media/api/v1" + suffix,
                     json.dumps(body) if body is not None else None,
                     {"Content-Type": "application/json"})
        response = conn.getresponse()
        return response.status, response.read()

    with (path / "nginx.out").open("w") as out:
        nginx = subprocess.Popen([str(NGINX), "-p", str(path), "-c", "nginx.conf"],
                                 stdout=out, stderr=out)
        try:
            log = path / "logs/error.log"
            await_condition("both RTMP listeners ready", lambda: log.exists()
                            and log.read_text().count("rtmp listener ready") == 2)
            name = "owned-play"
            slot = fnv("live/" + name) % 2
            owner_pid = int(re.search(rf"\] (\d+)#\d+: media: worker {slot} routing ready",
                                      log.read_text())[1])
            path_suffix = f"/streams/live/{name}"
            with closing(http.client.HTTPConnection("127.0.0.1", http_port, timeout=2)) as conn:
                status, body = request(conn, "POST", "/streams",
                                       {"application": "live", "name": name})
                assert status == 201, (status, body)

            def replica_has_stream():
                conn = http.client.HTTPConnection("127.0.0.1", http_port, timeout=2)
                try:
                    _, metrics = request(conn, "GET", "/metrics")
                    replica = f'nginx_media_worker_info{{worker="{1 - slot}",'.encode()
                    return (replica in metrics
                            and request(conn, "GET", path_suffix)[0] == 200)
                finally:
                    conn.close()

            await_condition("replica registry has the stream", replica_has_stream)
            assert play(port, owner_pid, name, True) == "start", "owner refused play"
            assert play(port, owner_pid, name, False) == "not found", "replica accepted play"
            assert play(port, owner_pid, name, False, advisory=True) == "not found"
            assert play(port, owner_pid, name + "-missing", True) == "not found"
            print("owner sends Play.Start; replica and missing stream send Play.StreamNotFound")
        finally:
            nginx.terminate()
            try:
                nginx.wait(timeout=5)
            except subprocess.TimeoutExpired:
                nginx.kill()
                nginx.wait(timeout=2)
    run.cleanup()


if __name__ == "__main__":
    main()
