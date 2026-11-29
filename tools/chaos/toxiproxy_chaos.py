#!/usr/bin/env python3
"""Chaos between real nodes with toxiproxy: the zone must keep serving its players through it.

A real head, validator and zone on loopback, with toxiproxy on the two TCP links the zone depends on:

    zone ──► [toxiproxy :22424] ──► head :24424
    zone ──► [toxiproxy :22428] ──► validator :24428

`demo_player` walks 4 players in the zone; an OBSERVER (the read-only UDP feed, `PKT_OBSERVE`)
counts the entity datagrams the zone broadcasts each second. Then, phase by phase:

    baseline         no toxics
    latency          +300 ms ±100 on both links, both directions
    validator-stall  the validator link swallows everything (toxic `timeout`, 0 = never closes)
    head-down        the head proxy DISABLED: connections refused/cut — the head is gone
    recovered        every toxic removed, every proxy back

What must hold in EVERY phase is the zone's own job: its broadcast keeps flowing at >= 50 % of the
baseline rate. Its dependencies failing is allowed to cost validation and routing, never the game
plane. After `recovered` the zone must reconnect to the head by itself.

`head-down` is the regression for the zone-tick freeze fixed alongside this script: the zone used to
reconnect to the head with an unbounded blocking loop INSIDE its tick, so a head outage stopped the
broadcast entirely.

    python3 tools/chaos/toxiproxy_chaos.py --build build
Exit status non-zero on any failed phase. Needs toxiproxy-server (tools/ci/install_tools.sh).
"""

import argparse
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

API = "http://127.0.0.1:8474"
HEAD, VAL_TCP, VAL_UDP, ZONE_UDP = 24424, 24428, 24427, 24425
HEAD_PROXY, VAL_PROXY = 22424, 22428
TOKEN = "chaos-observer-token"
PKT_ENTITY_TRANSFER, PKT_OBSERVE = 3, 18


def api(method, path, body=None):
    req = urllib.request.Request(API + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as r:
        return r.read()


def wait_port(port, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.3).close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


class Procs:
    def __init__(self, logdir):
        self.logdir, self.p = logdir, {}

    def start(self, name, argv, env=None):
        e = dict(os.environ)
        e.update(env or {})
        log = open(os.path.join(self.logdir, name + ".log"), "wb")
        self.p[name] = subprocess.Popen(argv, env=e, stdout=log, stderr=subprocess.STDOUT,
                                        start_new_session=True, cwd=self.logdir)

    def alive(self, name):
        return self.p[name].poll() is None

    def stop(self):
        for pr in self.p.values():
            if pr.poll() is None:
                os.killpg(pr.pid, signal.SIGTERM)
        for pr in self.p.values():
            try:
                pr.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(pr.pid, signal.SIGKILL)


def observe_rate(seconds):
    """Entity datagrams per second the zone broadcasts to a subscribed observer."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.05)
    hello = bytes([PKT_OBSERVE]) + struct.pack("<H", len(TOKEN)) + TOKEN.encode()
    got, end, last_hello = 0, time.time() + seconds, 0.0
    while time.time() < end:
        if time.time() - last_hello > 1.0:
            s.sendto(hello, ("127.0.0.1", ZONE_UDP))
            last_hello = time.time()
        try:
            data, _ = s.recvfrom(65536)
            if data and data[0] == PKT_ENTITY_TRANSFER:
                got += 1
        except socket.timeout:
            pass
    s.close()
    return got / seconds


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build")
    ap.add_argument("--phase-seconds", type=float, default=6.0)
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "dgs-chaos"))
    a = ap.parse_args()
    b = os.path.abspath(a.build)
    os.makedirs(a.out, exist_ok=True)
    tox = shutil.which("toxiproxy-server") or os.path.expanduser("~/.local/bin/toxiproxy-server")

    procs = Procs(a.out)
    failures = []
    try:
        procs.start("toxiproxy", [tox, "-host", "127.0.0.1", "-port", "8474"])
        if not wait_port(8474):
            sys.exit("toxiproxy-server did not start")
        for name, listen, up in (("head", HEAD_PROXY, HEAD), ("validator", VAL_PROXY, VAL_TCP)):
            api("POST", "/proxies", {"name": name, "listen": f"127.0.0.1:{listen}",
                                     "upstream": f"127.0.0.1:{up}", "enabled": True})

        local = {"HEAD_SERVER_HOST": "127.0.0.1", "PERSISTENCE_HOST": "127.0.0.1",
                 "PERSISTENCE_PORT": "22429"}
        procs.start("head", [os.path.join(b, "head_server_node")], local)
        if not wait_port(HEAD):
            sys.exit("head did not start")
        procs.start("validator", [os.path.join(b, "validador_node")],
                    dict(local, VALIDADOR_TCP_PORT=str(VAL_TCP), VALIDADOR_UDP_PORT=str(VAL_UDP)))
        wait_port(VAL_TCP)
        procs.start("zone", [os.path.join(b, "zone_node")], dict(
            local, HEAD_SERVER_PORT=str(HEAD_PROXY), VALIDATOR_HOST="127.0.0.1",
            VALIDATOR_TCP_PORT=str(VAL_PROXY), SOCIAL_HOST="127.0.0.1", SOCIAL_TCP_PORT="22430",
            ZONE_UDP_PORT=str(ZONE_UDP), GAME_MODULE_SO=os.path.join(b, "libstub_rules.so"),
            ZONE_RESTORE="0", ZONE_PERSIST_MS="0", DGS_OBSERVE_TOKEN=TOKEN, ENTITY_LEASE_MS="60000",
            CHUNK_X_MIN="0", CHUNK_X_MAX="100", CHUNK_Y_MIN="0", CHUNK_Y_MAX="100",
            CHUNK_Z_MIN="0", CHUNK_Z_MAX="100"))
        time.sleep(1.5)
        procs.start("players", [os.path.join(b, "demo_player"), "127.0.0.1", str(ZONE_UDP), "4"])
        time.sleep(2.0)

        def phase(name, setup, teardown=None):
            setup()
            time.sleep(0.5)
            rate = observe_rate(a.phase_seconds)
            alive = all(procs.alive(n) for n in ("head", "validator", "zone"))
            if teardown:
                teardown()
            return name, rate, alive

        results = [phase("baseline", lambda: None)]
        base = results[0][1]

        def add_latency():
            for px in ("head", "validator"):
                for stream in ("upstream", "downstream"):
                    api("POST", f"/proxies/{px}/toxics", {"name": f"lat_{stream}", "type": "latency",
                        "stream": stream, "attributes": {"latency": 300, "jitter": 100}})

        def clear_toxics():
            for px in ("head", "validator"):
                for t in json.loads(api("GET", f"/proxies/{px}/toxics")):
                    api("DELETE", f"/proxies/{px}/toxics/{t['name']}")

        results.append(phase("latency", add_latency, clear_toxics))
        results.append(phase("validator-stall", lambda: api(
            "POST", "/proxies/validator/toxics",
            {"name": "stall", "type": "timeout", "stream": "upstream", "attributes": {"timeout": 0}}),
            clear_toxics))
        results.append(phase("head-down",
                             lambda: api("POST", "/proxies/head", {"enabled": False}),
                             lambda: api("POST", "/proxies/head", {"enabled": True})))
        results.append(phase("recovered", lambda: None))

        print(f"{'phase':<16} {'entity datagrams/s':>20}  nodes")
        for name, rate, alive in results:
            ok = alive and base > 0 and rate >= 0.5 * base
            print(f"{name:<16} {rate:>20.1f}  {'alive' if alive else 'DEAD'}  {'ok' if ok else 'FAIL'}")
            if not ok:
                failures.append(name)
        if base <= 0:
            failures.append("baseline produced no broadcast (nothing to measure against)")

        # The zone must find the head again on its own after the outage.
        deadline = time.time() + 35
        reconnected = False
        while time.time() < deadline and not reconnected:
            with open(os.path.join(a.out, "zone.log"), "rb") as f:
                reconnected = b"Reconnected to HeadServer" in f.read()
            time.sleep(0.5)
        print(f"zone reconnected to the head after the outage: {'yes' if reconnected else 'NO'}")
        if not reconnected:
            failures.append("no reconnection to the head")
    finally:
        procs.stop()

    if failures:
        print("FAIL:", ", ".join(failures), f"(logs in {a.out})")
        return 1
    print("OK: the zone kept serving its players through every phase")
    return 0


if __name__ == "__main__":
    sys.exit(main())
