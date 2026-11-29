#!/usr/bin/env python3
"""Protocol fuzzing of LIVE DGS nodes with Boofuzz.

libFuzzer (tests/fuzz/) hammers the decoders in-process. This is the other half: the real binaries,
started as a cluster on loopback, fed malformed traffic over their real ports — framing, dispatch,
per-connection state, epoll loops, everything a decoder test cannot see.

What a FAIL means: after a test case, a node is DEAD (crash, ASan abort, std::terminate) or HUNG (the
head stops answering PKT_ZONE_LIST within the deadline). A node that drops a bad packet and keeps
serving is the correct outcome; it is not asked to answer garbage.

Use a sanitizer build (`-DDGS_ASAN=ON`) so a silent overflow becomes a death this script can see:

    python3 tools/fuzz/boofuzz_nodes.py --build build-asan --cases 4000

Exit status is non-zero if any node died or hung. The crashing case is written to --out.
"""

import argparse
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

try:
    from boofuzz import (BIG_ENDIAN, FuzzLoggerText, Session, Target, TCPSocketConnection,
                         UDPSocketConnection, s_block, s_byte, s_bytes, s_dword, s_get, s_initialize,
                         s_qword, s_random, s_size, s_static, s_word)
except ImportError:
    sys.exit("boofuzz is not installed: python3 -m pip install --user boofuzz")

# PacketType values (include/dgs/types.h).
PKT_METRICS, PKT_ENTITY_TRANSFER, PKT_CHAT, PKT_ZONE_QUERY, PKT_ZONE_LIST = 1, 3, 4, 5, 7
PKT_GHOST_DELTA, PKT_VALIDATE_REQ, PKT_SOCIAL_DELTA, PKT_ACCOUNT = 8, 9, 12, 13
PKT_REASSIGN, PKT_ZONE_REGION, PKT_OBSERVE, PKT_AUTH, PKT_ACTION, PKT_PING = 16, 17, 18, 22, 23, 25

HEAD_PORT, ZONE_UDP, VAL_UDP, VAL_TCP, SOCIAL_TCP = 24424, 24425, 24427, 24428, 24430
# PLAYER ports (include/dgs/player_listener.h): the surface open to the internet, so fuzzed too. Below
# Linux's ephemeral range on purpose (the old 424xx defaults were inside it; the 244xx ones are not).
HEAD_PLAYER, SOCIAL_PLAYER = 21791, 21792


# ------------------------------------------------------------------------------------------------
# Cluster
# ------------------------------------------------------------------------------------------------

class Cluster:
    def __init__(self, build, logdir):
        self.build, self.logdir, self.procs = build, logdir, {}

    def start(self, name, binary, env):
        e = dict(os.environ)
        e.update(env)
        log = open(os.path.join(self.logdir, name + ".log"), "ab")
        self.procs[name] = subprocess.Popen([os.path.join(self.build, binary)], env=e,
                                            stdout=log, stderr=subprocess.STDOUT,
                                            start_new_session=True)

    def up(self):
        local = {"HEAD_SERVER_HOST": "127.0.0.1", "PERSISTENCE_HOST": "127.0.0.1",
                 "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                 "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
        self.start("head", "head_server_node", dict(local, PLAYER_PORT=str(HEAD_PLAYER)))
        wait_port(HEAD_PORT)
        self.start("validator", "validador_node", local)
        wait_port(VAL_TCP)
        self.start("social", "social_node", dict(local, SOCIAL_RESTORE="0", SOCIAL_PLAYER_PORT=str(SOCIAL_PLAYER)))
        wait_port(SOCIAL_TCP)
        stub = os.path.join(self.build, "libstub_rules.so")
        self.start("zone", "zone_node", dict(local, GAME_MODULE_SO=stub, ZONE_RESTORE="0",
                                             ZONE_PERSIST_MS="0", CHUNK_X_MIN="0", CHUNK_X_MAX="4",
                                             CHUNK_Y_MIN="0", CHUNK_Y_MAX="4", CHUNK_Z_MIN="0",
                                             CHUNK_Z_MAX="4"))
        time.sleep(1.0)

    def dead(self):
        return {n: p.returncode for n, p in self.procs.items() if p.poll() is not None}

    def down(self):
        for p in self.procs.values():
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGTERM)
        for p in self.procs.values():
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)


def wait_port(port, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.3).close()
            return
        except OSError:
            time.sleep(0.1)
    raise SystemExit(f"port {port} never opened")


def framed(payload):
    return struct.pack(">I", len(payload)) + payload


def head_answers(timeout=2.0):
    """Liveness that a hung epoll loop cannot fake: the kernel accepts into the backlog on its own, so
    a successful connect proves nothing. The head must ANSWER a PKT_ZONE_LIST."""
    try:
        with socket.create_connection(("127.0.0.1", HEAD_PORT), timeout=timeout) as s:
            s.sendall(framed(bytes([PKT_ZONE_LIST])))
            s.settimeout(timeout)
            hdr = s.recv(4)
            return len(hdr) == 4
    except OSError:
        return False


# ------------------------------------------------------------------------------------------------
# Protocol models
# ------------------------------------------------------------------------------------------------

def tcp_requests():
    """Framed TCP packets ([len:4 BE][type:1][fields]). The length is itself fuzzed: a lying prefix is
    the first thing an attacker tries on a framed stream."""
    defs = []

    def framed_req(name, ptype, body):
        s_initialize(name)
        s_size("payload", length=4, endian=BIG_ENDIAN, fuzzable=True)
        with s_block("payload"):
            s_byte(ptype, name="type", fuzzable=False)
            body()
        defs.append(name)

    framed_req("zone_query", PKT_ZONE_QUERY,
               lambda: (s_dword(1, name="uuid"), s_dword(0, name="cx"), s_dword(0, name="cy"),
                        s_dword(0, name="cz")))
    framed_req("zone_list", PKT_ZONE_LIST, lambda: s_random(b"", 0, 64, num_mutations=300, name="tail"))
    framed_req("metrics", PKT_METRICS, lambda: s_random(b"\x00" * 64, 0, 512, num_mutations=300, name="blob"))
    framed_req("auth", PKT_AUTH,
               lambda: (s_bytes(b"\x00" * 16, size=16, name="nonce"),
                        s_qword(int(time.time() * 1000), name="ts"),
                        s_bytes(b"\x00" * 32, size=32, name="mac")))
    framed_req("entity_transfer", PKT_ENTITY_TRANSFER,
               lambda: (s_byte(0, name="etype"), s_dword(7, name="uuid"), s_dword(0, name="cx"),
                        s_dword(0, name="cy"), s_dword(0, name="cz"), s_dword(0, name="px"),
                        s_dword(0, name="py"), s_dword(0, name="pz"), s_word(0, name="angle"),
                        s_word(4, name="dataSize"), s_bytes(b"abcd", name="data"),
                        s_random(b"\x00" * 32, 0, 128, num_mutations=300, name="state_stats")))
    framed_req("reassign", PKT_REASSIGN, lambda: s_random(b"\x00" * 24, 0, 256, num_mutations=300, name="blob"))
    framed_req("region", PKT_ZONE_REGION,
               lambda: (s_dword(0, name="cx"), s_dword(0, name="cy"), s_dword(0, name="cz"),
                        s_dword(1, name="src"), s_dword(8, name="size"),
                        s_bytes(b"\x00" * 8, name="data")))
    framed_req("chat", PKT_CHAT, lambda: s_random(b"\x00" * 64, 0, 400, num_mutations=300, name="blob"))
    framed_req("social_delta", PKT_SOCIAL_DELTA, lambda: s_random(b"\x00" * 22, 0, 64, num_mutations=300, name="blob"))
    framed_req("account", PKT_ACCOUNT, lambda: s_random(b"\x00" * 16, 0, 64, num_mutations=300, name="blob"))
    framed_req("validate", PKT_VALIDATE_REQ, lambda: s_random(b"\x00" * 128, 0, 512, num_mutations=300, name="blob"))
    framed_req("action", PKT_ACTION, lambda: s_random(b"\x00" * 32, 0, 256, num_mutations=300, name="blob"))

    s_initialize("raw_stream")
    s_random(b"\x00\x00\x00\x05\x05", 1, 2048, num_mutations=300, name="bytes")
    defs.append("raw_stream")
    return defs


def udp_requests():
    """Datagrams: no framing, one packet per datagram (zone ingest, validator UDP)."""
    defs = []
    s_initialize("udp_entity")
    s_byte(PKT_ENTITY_TRANSFER, name="type")
    s_byte(0, name="etype"); s_dword(9, name="uuid")
    s_dword(0, name="cx"); s_dword(0, name="cy"); s_dword(0, name="cz")
    s_dword(0, name="px"); s_dword(0, name="py"); s_dword(0, name="pz")
    s_word(0, name="angle"); s_word(0, name="dataSize")
    s_random(b"\x00" * 32, 0, 4200, num_mutations=300, name="tail")
    defs.append("udp_entity")
    s_initialize("udp_ping")
    s_byte(PKT_PING, name="type"); s_dword(1, name="seq"); s_qword(0, name="t")
    defs.append("udp_ping")
    s_initialize("udp_observe")
    s_byte(PKT_OBSERVE, name="type"); s_random(b"token", 0, 300, num_mutations=300, name="token")
    defs.append("udp_observe")
    s_initialize("udp_raw")
    s_random(b"\x03", 1, 1400, num_mutations=300, name="bytes")
    defs.append("udp_raw")
    return defs


# ------------------------------------------------------------------------------------------------
# Run
# ------------------------------------------------------------------------------------------------

def run(args):
    logdir = args.out
    os.makedirs(logdir, exist_ok=True)
    cluster = Cluster(args.build, logdir)
    cluster.up()
    failures = []

    def check(target, fuzz_data_logger, session, *a, **kw):
        dead = cluster.dead()
        if dead:
            failures.append((session.total_mutant_index, f"died: {dead}", session.last_send))
            raise SystemExit
        if not head_answers():
            failures.append((session.total_mutant_index, "head stopped answering", session.last_send))
            raise SystemExit

    tcp = tcp_requests()
    udp = udp_requests()
    plan = [("head", TCPSocketConnection("127.0.0.1", HEAD_PORT), tcp),
            ("head-player", TCPSocketConnection("127.0.0.1", HEAD_PLAYER), tcp),
            ("social-player", TCPSocketConnection("127.0.0.1", SOCIAL_PLAYER), tcp),
            ("validator-tcp", TCPSocketConnection("127.0.0.1", VAL_TCP), tcp),
            ("social", TCPSocketConnection("127.0.0.1", SOCIAL_TCP), tcp),
            ("zone-udp", UDPSocketConnection("127.0.0.1", ZONE_UDP), udp),
            ("validator-udp", UDPSocketConnection("127.0.0.1", VAL_UDP), udp)]

    log = open(os.path.join(logdir, "boofuzz.txt"), "w")
    try:
        for name, conn, reqs in plan:
            session = Session(target=Target(connection=conn), web_port=None,
                              fuzz_loggers=[FuzzLoggerText(file_handle=log)],
                              db_filename=os.path.join(logdir, f"{name}.db"),
                              post_test_case_callbacks=[check], index_end=args.cases,
                              receive_data_after_fuzz=False, check_data_received_each_request=False,
                              sleep_time=0, restart_sleep_time=0, crash_threshold_request=10 ** 9,
                              crash_threshold_element=10 ** 9, reuse_target_connection=False)
            for r in reqs:
                session.connect(s_get(r))
            print(f"[boofuzz] {name}: up to {args.cases} cases", flush=True)
            try:
                session.fuzz()
            except SystemExit:
                pass
            print(f"[boofuzz] {name}: {session.total_mutant_index} cases sent", flush=True)
            if failures:
                break
    finally:
        cluster.down()

    if failures:
        idx, why, data = failures[0]
        path = os.path.join(logdir, "crash.bin")
        with open(path, "wb") as f:
            f.write(data or b"")
        print(f"[boofuzz] FAIL at case {idx}: {why}; payload -> {path}; node logs in {logdir}")
        return 1
    print("[boofuzz] OK: every node alive and the head still answering after every case")
    return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build-asan")
    ap.add_argument("--cases", type=int, default=3000, help="max test cases per target")
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "dgs-boofuzz"))
    sys.exit(run(ap.parse_args()))
