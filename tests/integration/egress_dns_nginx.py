#!/usr/bin/env python3
"""Loopback DNS exercises SRT/RTMP literals, hostname failure and recovery."""

from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import shlex
import socket
import struct
import subprocess
import tempfile
import threading

from routed_admission_nginx import NGINX, ROOT
from routed_sources_nginx import await_condition, free_port


# Redirect only this test subprocess's real c-ares channel, never the host DNS.
DNS_OVERRIDE = r'''
#include <ares.h>
#include <arpa/inet.h>
#include <dlfcn.h>

int ares_init_options(ares_channel *channel, const struct ares_options *options,
    int mask)
{
    int (*init)(ares_channel *, const struct ares_options *, int) =
        dlsym(RTLD_NEXT, "ares_init_options");
    struct ares_options local = *options;
    struct in_addr server = { .s_addr = htonl(INADDR_LOOPBACK) };
    local.servers = &server;
    local.nservers = 1;
    local.udp_port = DNS_PORT;
    local.tcp_port = DNS_PORT;
    local.lookups = "b";
    local.flags = ARES_FLAG_NOSEARCH | ARES_FLAG_NOALIASES;
    return init(channel, &local, mask | ARES_OPT_SERVERS | ARES_OPT_UDP_PORT
                | ARES_OPT_TCP_PORT | ARES_OPT_LOOKUPS | ARES_OPT_FLAGS);
}
'''


def answer_dns(server, recovered, ready, rotated, stop):
    server.settimeout(0.1)
    queries = {}
    while not stop.is_set():
        try:
            data, sender = server.recvfrom(2048)
        except socket.timeout:
            continue
        pos = 12
        labels = []
        while data[pos]:
            length = data[pos]
            labels.append(data[pos + 1:pos + 1 + length].decode())
            pos += length + 1
        qtype = int.from_bytes(data[pos + 1:pos + 3], "big")
        question = data[12:pos + 5]
        if labels[0] == "silent":
            ready.set()
            continue
        answers = []
        flags = 0x8180
        if labels[0].endswith("-retry") and not recovered.is_set():
            flags |= 3  # NXDOMAIN
        elif qtype == 1 and labels[0].endswith("-rotate"):
            name = labels[0]
            count = queries.get(name, 0)
            queries[name] = count + 1
            if count > 0:
                rotated[name].set()
            # Dead first, then last: a retry using a raw positional index
            # selects the same dead address on both answers indefinitely.
            addresses = ["127.0.0.0", "127.0.0.1"]
            if count % 2:
                addresses.reverse()
            answers = [socket.inet_aton(address) for address in addresses]
        elif qtype == 1 and labels[0] != "ipv6":
            answers = [socket.inet_aton("127.0.0.1")]
        elif qtype == 28 and labels[0] == "ipv6":
            answers = [socket.inet_pton(socket.AF_INET6, "::1")]
        response = data[:2] + struct.pack("!HHHHH", flags, 1, len(answers), 0, 0) + question
        for answer in answers:
            response += b"\xc0\x0c" + struct.pack("!HHIH", qtype, 1, 300, len(answer)) + answer
        server.sendto(response, sender)


def exercise(run, resolver):
    rtmp = free_port(socket.SOCK_STREAM)
    http_port = free_port(socket.SOCK_STREAM)
    while http_port == rtmp:
        http_port = free_port(socket.SOCK_STREAM)
    srt = free_port(socket.SOCK_DGRAM)
    (run / "logs").mkdir()
    (run / "nginx.conf").write_text(f"""worker_processes 1;
master_process off;
daemon off;
error_log logs/error.log info;
media_ingest_secret {run}/ingest.secret;
media_srt_listen 127.0.0.1:{srt};
media_rtmp_listen 127.0.0.1:{rtmp};
events {{ worker_connections 128; }}
http {{ server {{ listen 127.0.0.1:{http_port}; location /media/api/ {{ media_api; }} }} }}
""")
    preload = run / "dns.so"
    flags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "libcares"], text=True))
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), *flags, "-shared", "-fPIC",
                    f"-DDNS_PORT={resolver.getsockname()[1]}", "-x", "c", "-", "-ldl",
                    "-o", str(preload)], input=DNS_OVERRIDE, text=True, check=True)
    recovered, ready, stop = threading.Event(), threading.Event(), threading.Event()
    rotated = {name: threading.Event() for name in ("srt-rotate", "rtmp-rotate")}
    dns_thread = threading.Thread(target=answer_dns,
                                  args=(resolver, recovered, ready, rotated, stop))
    dns_thread.start()
    with (run / "nginx.out").open("w") as out:
        try:
            nginx = subprocess.Popen([str(NGINX), "-p", str(run), "-c", "nginx.conf"],
                                     stdout=out, stderr=out,
                                     env={**os.environ, "LD_PRELOAD": str(preload)})
            try:
                check_destinations(run, rtmp, srt, http_port, recovered, ready, rotated)
            finally:
                nginx.terminate()
                try:
                    nginx.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    nginx.kill()
                    nginx.wait(timeout=2)
        finally:
            stop.set()
            dns_thread.join()


def check_destinations(run, rtmp, srt, http_port, recovered, ready, rotated):
    def request(path, body):
        with closing(http.client.HTTPConnection("127.0.0.1", http_port, timeout=2)) as conn:
            conn.request("POST", "/media/api/v1" + path, json.dumps(body),
                         {"Content-Type": "application/json"})
            response = conn.getresponse()
            result = response.read()
            assert response.status in (200, 201), (path, response.status, result)
            return json.loads(result)

    def add(protocol, ident, host, port, loop=True):
        body = {"type": protocol, "id": ident, "host": host, "port": port}
        if loop:
            request("/streams", {"application": "live", "name": ident})
            body["streamid"] = request(f"/streams/live/{ident}/sources",
                                       {"type": protocol, "id": "loop"})["key"]
        return request("/streams/live/origin/destinations", body)

    path = run / "logs/error.log"

    def log():
        return path.read_text() if path.exists() else ""

    def wait(message):
        await_condition(message, lambda: message in log())

    wait("srt listener ready")
    wait("rtmp listener ready")
    request("/streams", {"application": "live", "name": "origin"})
    add("srt", "silent", "silent.example.test", srt, loop=False)
    assert ready.wait(2), "silent DNS server did not see the query"
    add("srt", "srt-literal", "127.0.0.1", srt)
    add("rtmp", "rtmp-literal", "127.0.0.1", rtmp)
    add("srt", "srt-retry", "srt-retry.example.test", srt)
    add("rtmp", "rtmp-retry", "rtmp-retry.example.test", rtmp)
    wait("srt source open live/srt-literal")
    wait("rtmp publisher stream=live/rtmp-literal")
    wait("srt output DNS lookup failed for srt-retry.example.test")
    wait("rtmp destination rtmp-retry DNS lookup failed for rtmp-retry.example.test")
    recovered.set()
    wait("srt source open live/srt-retry")
    wait("rtmp publisher stream=live/rtmp-retry")
    print("IPv4 literals connect and failed SRT/RTMP DNS lookups recover on retry")

    with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as peer:
        peer.bind(("::1", 0))
        peer.listen()
        peer.settimeout(4)
        port = peer.getsockname()[1]
        add("rtmp", "rtmp-ipv6-literal", "[::1]", port, loop=False)
        add("rtmp", "rtmp-ipv6-name", "ipv6.example.test", port, loop=False)
        for _ in range(2):
            conn, addr = peer.accept()
            with conn:
                conn.settimeout(2)
                assert addr[0] == "::1" and conn.recv(1) == b"\x03", "no RTMP handshake"
        wait("rtmp destination rtmp-ipv6-literal connected")
        wait("rtmp destination rtmp-ipv6-name connected")
        print("RTMP connects to both an IPv6 literal and an AAAA-only name")

    # Use an external IPv6 SRT listener; nginx-media's ingress remains IPv4.
    with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as port_probe:
        port_probe.bind(("::1", 0))
        port = port_probe.getsockname()[1]
    with (run / "srt-ipv6.log").open("w") as out:
        sink = subprocess.Popen(["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error",
                                 "-i", f"srt://[::1]:{port}?mode=listener", "-f", "null", "-"],
                                stdout=out, stderr=out)
        try:
            add("srt", "srt-ipv6", "ipv6.example.test", port, loop=False)
            # The three earlier SRT destinations occupy slots 0..2.
            wait("srt output 3 connected")
        finally:
            sink.terminate()
            try:
                sink.wait(timeout=3)
            except subprocess.TimeoutExpired:
                sink.kill()
                sink.wait(timeout=2)
    print("SRT connects to an IPv6-only listener through an AAAA-only name")

    add("srt", "srt-rotate", "srt-rotate.example.test", srt)
    add("rtmp", "rtmp-rotate", "rtmp-rotate.example.test", rtmp)
    wait("srt output 4 not connected")
    for name, event in rotated.items():
        assert event.wait(4), f"{name} did not query DNS again after its failed connection"
    wait("srt source open live/srt-rotate")
    wait("rtmp publisher stream=live/rtmp-rotate")
    print("Fresh DNS lookups reach the healthy address despite alternating answer order")


def main():
    (ROOT / ".build").mkdir(exist_ok=True)
    # Leave logs on failure, as other integration scripts do under .build/.
    run = Path(tempfile.mkdtemp(prefix="egress-dns-", dir=ROOT / ".build"))
    print(f"egress DNS logs: {run}", flush=True)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as resolver:
        resolver.bind(("127.0.0.1", 0))
        exercise(run, resolver)


if __name__ == "__main__":
    main()
