#!/usr/bin/env python3
"""
stress_cluster — how many players a real DGS cluster holds while EVERYBODY keeps changing zone.

Starts a real cluster on this machine (head, N narrow zones in a row, validator, world), with
per-session UDP keys on (so every player speaks as itself, as in production), then ramps the number
of players with `fill_world`, ALL of them crossing zone borders over and over. Each stage measures:

  · zone tick p99 and ticks over budget (from every zone's /metrics),
  · handoffs completed (zones' logs: "handoff ACKED"),
  · entity CONSERVATION: what the zones serve vs. how many players there are,
  · whether the load generator itself kept its send rate (if not, the row is harness-bound),
  · node deaths.

The ramp stops at the first limit and reports the maximum the cluster SUSTAINED. It fails (exit 1)
only on correctness: a node died, or entities were lost below capacity. Hitting the capacity ceiling
is the result, not a failure.

  stress_cluster.py --build build --max-players 2048 --seconds 25 --zones 4 --out /tmp/dgs-stress
Writes a markdown summary (also to $GITHUB_STEP_SUMMARY when set), results.json and every node's log.
"""
import argparse, json, os, re, signal, subprocess, sys, time, urllib.request

HEAD_NODE, HEAD_PLAYER = 24424, 24434
VAL_UDP, VAL_TCP = 24427, 24428
WORLD_NODE, WORLD_PLAYER = 24431, 24441
ZONE_UDP0, METRICS0 = 24500, 24600
CHUNK_M = 100.0                       # small chunks: a crosser changes zone every few tenths of a second
BASE = 50                             # first chunk on X
TICK_BUDGET_MS = 16.7
GEN_PER_PROC = 128                    # players per fill_world process

NO_SCALING = {   # the orchestrator must not split / merge zones while we measure them
    "EVAL_LOAD_RAM": "100", "EVAL_LOAD_TICK_MS": "1e9", "EVAL_LOAD_ENTITIES": "0",
    "EVAL_MERGE_LOAD_RAM": "0", "EVAL_MERGE_WINDOW_S": "100000000", "EVAL_NET_ASYMM": "1e9",
    "EVAL_FAIL_THRESH": "1e9", "EVAL_COOLDOWN_S": "100000000", "DGS_SPAWN_BACKEND": "local",
}


class Cluster:
    def __init__(self, build, out, zones, width, validator_module="", interest_m=0.0):
        self.build, self.out, self.zones, self.width = build, out, zones, width
        self.interest_m = interest_m
        self.validator_module = validator_module
        self.procs = {}
        self.base_env = dict(os.environ)
        for k in ("DGS_TLS_CERT", "DGS_TLS_KEY", "DGS_TLS_CA"):
            self.base_env.pop(k, None)
        self.base_env.update({
            "DGS_UDP_MASTER": "stress-master", "DGS_UDP_KEY": "stress-group",
            "DGS_CLUSTER_SECRET": "stress-secret",
            "HEAD_SERVER_HOST": "127.0.0.1", "HEAD_SERVER_PORT": str(HEAD_NODE),
            "VALIDATOR_HOST": "127.0.0.1", "VALIDATOR_TCP_PORT": str(VAL_TCP),
            "SOCIAL_HOST": "127.0.0.1", "SOCIAL_TCP_PORT": "24430",
            "PERSISTENCE_HOST": "127.0.0.1", "PERSISTENCE_PORT": "24429",
            "WORLD_HOST": "127.0.0.1", "WORLD_PORT": str(WORLD_NODE),
            "CHUNK_SIZE_X": str(CHUNK_M), "CHUNK_SIZE_Y": str(CHUNK_M), "CHUNK_SIZE_Z": str(CHUNK_M),
            "ASAN_OPTIONS": "detect_leaks=0",
        })
        self.base_env.update(NO_SCALING)

    def start(self, name, binary, env):
        e = dict(self.base_env); e.update(env)
        log = open(os.path.join(self.out, name + ".log"), "ab")
        self.procs[name] = subprocess.Popen([os.path.join(self.build, binary)], env=e, stdout=log,
                                            stderr=subprocess.STDOUT, start_new_session=True,
                                            cwd=self.out)

    def up(self):
        self.start("head", "head_server_node", {"PLAYER_PORT": str(HEAD_PLAYER), "METRICS_PORT": str(METRICS0 + 99)})
        time.sleep(1.0)
        self.start("world", "world_node", {"WORLD_TCP_PORT": str(WORLD_NODE), "WORLD_PLAYER_PORT": str(WORLD_PLAYER),
                                           "WORLD_STATE_FILE": os.path.join(self.out, "world.state")})
        stub = os.path.join(self.build, "stub_rules.so")
        vso = os.path.join(self.build, self.validator_module) if self.validator_module else ""
        self.start("validator", "validador_node", {"VALIDADOR_UDP_PORT": str(VAL_UDP), "VALIDADOR_TCP_PORT": str(VAL_TCP),
                                                   "GAME_MODULE_SO": vso})
        time.sleep(0.5)
        for i in range(self.zones):
            x0 = BASE + i * self.width
            x1 = x0 + self.width - 1
            if i == 0: x0 = 0                       # the outer zones take the rest of the world
            if i == self.zones - 1: x1 = 100000
            self.start(f"zone{i}", "zone_node", {
                "ZONE_UDP_PORT": str(ZONE_UDP0 + i), "MY_POD_IP": "127.0.0.1",
                "METRICS_PORT": str(METRICS0 + i), "GAME_MODULE_SO": stub,
                "CHUNK_X_MIN": str(x0), "CHUNK_X_MAX": str(x1),
                "CHUNK_Y_MIN": "0", "CHUNK_Y_MAX": "100000", "CHUNK_Z_MIN": "0", "CHUNK_Z_MAX": "100000",
                "ENTITY_LEASE_MS": "5000", "HANDOFF_RETRY_MS": "300", "ZONE_PERSIST_MS": "0",
                "CLIENT_MAX_SPEED_MPS": "1000", "INTEREST_RADIUS_M": str(self.interest_m),
            })
        time.sleep(3.0)

    def dead(self):
        return {n: p.returncode for n, p in self.procs.items() if p.poll() is not None}

    def down(self):
        for p in self.procs.values():
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGTERM)
        for p in self.procs.values():
            try: p.wait(timeout=5)
            except subprocess.TimeoutExpired: os.killpg(p.pid, signal.SIGKILL)


def scrape(port):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=3) as r:
            return r.read().decode()
    except Exception:
        return ""


def metric(text, name):
    m = re.search(rf"^{re.escape(name)}(?:{{[^}}]*}})? ([-+0-9.eE]+)$", text, re.M)
    return float(m.group(1)) if m else None


def buckets(text, name):
    out = []
    for le, v in re.findall(rf'^{re.escape(name)}_bucket{{[^}}]*le="([^"]+)"}} ([0-9.]+)$', text, re.M):
        out.append((float("inf") if le == "+Inf" else float(le), float(v)))
    return out


def p99(before, after):
    """p99 from the DIFFERENCE of two cumulative histograms (only this stage's ticks)."""
    b = dict(before)
    diff = [(le, v - b.get(le, 0.0)) for le, v in after]
    total = diff[-1][1] if diff else 0
    if total <= 0: return None, 0
    for le, cum in diff:
        if cum >= 0.99 * total: return le, total
    return float("inf"), total


def count_in(path, needle):
    try:
        with open(path, errors="replace") as f: return sum(1 for line in f if needle in line)
    except FileNotFoundError: return 0


def stage(cluster, players, seconds, out, crossing=1.0, data_bytes=0):
    zones = cluster.zones
    before = [scrape(METRICS0 + i) for i in range(zones)]
    acked0 = sum(count_in(os.path.join(out, f"zone{i}.log"), "handoff ACKED") for i in range(zones))
    # The load is split over SEVERAL fill_world processes (GEN_PER_PROC players each), started together:
    # one process tops out around a couple of hundred players (it seals, sends and drains every socket
    # on one thread), and a harness-bound row says nothing about the cluster.
    procs, n_proc = [], max(1, (players + GEN_PER_PROC - 1) // GEN_PER_PROC)
    for k in range(n_proc):
        part = min(GEN_PER_PROC, players - k * GEN_PER_PROC)
        env = dict(cluster.base_env)
        env.update({"FILL_HEAD_PORT": str(HEAD_PLAYER), "CHUNK_SIZE_M": str(CHUNK_M),
                    "FILL_CHUNK_BASE": str(BASE), "FILL_SPREAD_CHUNKS": str(zones * cluster.width),
                    "FILL_CROSSERS": str(int(part * crossing)), "FILL_CROSS_SPEED_MPS": "150", "FILL_CROSS_START_M": "10",
                    "FILL_UUID_BASE": str(100000 + players * 10 + k * GEN_PER_PROC), "FILL_ANNOUNCE_MS": "300", "FILL_HZ": "20",
                    "FILL_DATA_BYTES": str(data_bytes)})
        procs.append(subprocess.Popen([os.path.join(cluster.build, "fill_world"), str(part), str(seconds)], env=env,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True))
    res = {}
    with open(os.path.join(out, f"fill_{players}.log"), "w") as log:
        for p in procs:
            try: outp, _ = p.communicate(timeout=seconds + 120)
            except subprocess.TimeoutExpired: p.kill(); outp, _ = p.communicate()
            log.write(outp)
            m = re.search(r"^RESULT (.*)$", outp or "", re.M)
            if not m: continue
            for kv in m.group(1).split():
                k_, v = kv.split("=")
                if k_ == "seconds": res[k_] = max(res.get(k_, 0.0), float(v))
                else: res[k_] = res.get(k_, 0.0) + float(v)
    time.sleep(1.0)
    after = [scrape(METRICS0 + i) for i in range(zones)]
    acked = sum(count_in(os.path.join(out, f"zone{i}.log"), "handoff ACKED") for i in range(zones)) - acked0
    worst_p99, overruns, ticks, served = 0.0, 0.0, 0.0, 0.0
    for i in range(zones):
        p, n = p99(buckets(before[i], "dgs_zone_tick_ms"), buckets(after[i], "dgs_zone_tick_ms"))
        if p is not None: worst_p99 = max(worst_p99, p)
        ticks += n
        overruns += (metric(after[i], "dgs_zone_tick_overrun_total") or 0) - (metric(before[i], "dgs_zone_tick_overrun_total") or 0)
        served += metric(after[i], "dgs_zone_entities") or 0
    # WHERE the slow ticks went: the phase with the worst p99 across zones (zone_node phase histograms).
    phase_p99 = {}
    for ph in ("udp", "val", "head", "sim", "xfer", "bcast", "rest"):
        worst = 0.0
        for i in range(zones):
            pp, _ = p99(buckets(before[i], f"dgs_zone_phase_{ph}_ms"), buckets(after[i], f"dgs_zone_phase_{ph}_ms"))
            if pp is not None: worst = max(worst, pp)
        phase_p99[ph] = worst
    # The players stopped when fill_world exited: what the zones still hold right after is what they
    # had at the end (leases are 5 s). Mid-handoff a player can briefly be in two zones, or none.
    achieved = res.get("achieved_rate", 0); target = res.get("target_rate", 1) or 1
    return {
        "players": players, "seconds": seconds,
        "sent": int(res.get("sent", 0)), "achieved_ratio": round(achieved / target, 3),
        "crossings": int(res.get("crossings", 0)), "handoffs_acked": acked,
        "queries": int(res.get("queries", 0)), "placed": int(res.get("placed", 0)),
        # CONSERVATION from the players' side: how many still hear their own echo at the end (a player
        # the handoffs lost stops hearing itself). `entities_served` counts at-least-once duplicates too
        # (a player is briefly in two zones mid-handoff), so it is shown but not judged.
        "entities_served": int(served), "self_ok": int(res.get("self_ok", 0)),
        "conservation": round(res.get("self_ok", 0) / players, 3) if players else 0,
        "tick_p99_ms": worst_p99, "ticks": int(ticks), "overrun_ratio": round(overruns / ticks, 4) if ticks else 0,
        "phase_p99_ms": phase_p99,
        "slowest_phase": max(phase_p99, key=phase_p99.get) if phase_p99 else "",
        "dead": cluster.dead(),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build")
    ap.add_argument("--out", default="/tmp/dgs-stress")
    ap.add_argument("--max-players", type=int, default=2048)
    ap.add_argument("--start", type=int, default=128)
    ap.add_argument("--seconds", type=int, default=25)
    ap.add_argument("--zones", type=int, default=4)
    ap.add_argument("--crossing", type=float, default=1.0, help="fraction of players crossing zones (1 = all)")
    # 0 = everybody sees everybody (the N×M worst case). A real game sets a radius: nobody is sent 4 000
    # players. Run both — the worst case says where the egress wall is, the radius says what a game gets.
    ap.add_argument("--interest-radius", type=float, default=0.0, help="INTEREST_RADIUS_M on the zones (0 = all)")
    ap.add_argument("--stages", default="", help="explicit player counts, e.g. 50,200,2000,20000 (instead of doubling)")
    ap.add_argument("--keep-going", action="store_true", help="measure every stage; report limits instead of stopping")
    ap.add_argument("--data-bytes", type=int, default=0, help="payload per update (0..4096): the 'lots of data' knob")
    ap.add_argument("--width", type=int, default=1, help="zone width in chunks (1 = a border every 100 m)")
    # '' = the validator's GENERIC path (speed with an accumulated tolerance). The toy stub_rules.so
    # checks dist <= speed*dt*1.5 with NO margin, so two updates of one player arriving in the same
    # burst (dt ~ 0) read as a teleport: measured, 12 000 false "violations" in 10 s at 32 players and
    # 0 with the generic path. It is a test toy, not a rule to stress.
    ap.add_argument("--validator-module", default="", help="rules .so for the validator ('' = generic path)")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    build = os.path.abspath(a.build)

    cluster = Cluster(build, a.out, a.zones, a.width, a.validator_module, a.interest_radius)
    rows, verdict, failed = [], "", False
    try:
        cluster.up()
        if cluster.dead():
            print("cluster did not start:", cluster.dead()); return 1
        plan = [int(x) for x in a.stages.split(",")] if a.stages else None
        n = plan.pop(0) if plan else a.start
        try:
            import resource
            fd_limit = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
        except Exception:
            fd_limit = 65536
        while n <= (max(int(x) for x in a.stages.split(",")) if a.stages else a.max_players):
            # One UDP socket per player in the generators, plus the cluster's own: a stage that cannot
            # get its sockets would measure the harness failing, not the cluster. Recorded, not run.
            if n + 2048 > fd_limit:
                rows.append({"players": n, "skipped": f"needs ~{n} sockets, this machine allows {fd_limit} "
                             f"(it does not fit on ONE machine: distribute the load)"})
                print(f"[stress] stage {n}: SKIPPED (fd limit {fd_limit})", flush=True)
                if not plan: break
                n = plan.pop(0); continue
            print(f"[stress] stage: {n} players, {int(a.crossing*100)}% crossing zones, {a.data_bytes} B payload, {a.seconds}s", flush=True)
            row = stage(cluster, n, a.seconds, a.out, a.crossing, a.data_bytes)
            rows.append(row)
            print("[stress]", json.dumps(row), flush=True)
            if a.keep_going:
                # The CURVE: every stage is measured, whatever happened before. Only a cluster that
                # cannot even run (all nodes dead) stops it.
                if row["dead"] and len(row["dead"]) >= len(cluster.procs):
                    verdict = f"the cluster died at {n} players: {row['dead']}"; break
                if not plan: break
                n = plan.pop(0); continue
            if row["dead"]:
                verdict, failed = f"node died at {n} players: {row['dead']}", True; break
            if row["achieved_ratio"] < 0.85:
                verdict = f"the LOAD GENERATOR could not keep its rate at {n} players (harness-bound, not the cluster)"; break
            if row["tick_p99_ms"] > TICK_BUDGET_MS or row["overrun_ratio"] > 0.01:
                verdict = f"capacity reached at {n} players: zone tick p99 {row['tick_p99_ms']} ms over the {TICK_BUDGET_MS} ms budget"; break
            if row["conservation"] < 0.95:
                verdict, failed = (f"players LOST at {n}: only {row['self_ok']} still hear themselves "
                                   f"(the cluster dropped {n - row['self_ok']})"), True; break
            if row["handoffs_acked"] == 0 and a.crossing > 0:
                verdict, failed = f"no handoff completed at {n} players although they crossed {row['crossings']} borders", True; break
            n *= 2
        if not verdict and a.keep_going:
            verdict = "curve measured over every stage (keep-going: limits are reported, not enforced)"
        if not verdict:
            verdict = f"held {rows[-1]['players']} players (the configured maximum) with every limit respected"
    finally:
        cluster.down()

    sustained = 0
    for r in rows:
        if r.get("skipped"): continue
        if not r["dead"] and r["achieved_ratio"] >= 0.85 and r["tick_p99_ms"] <= TICK_BUDGET_MS and r["conservation"] >= 0.95:
            sustained = r["players"]
    md = ["## DGS stress — players crossing zones", "",
          f"Cluster: head + {a.zones} zones (each {a.width} chunk of {CHUNK_M:.0f} m wide) + validator + world, "
          f"per-session UDP keys on. Every player crosses zone borders at 150 m/s. Interest radius: "
          f"{'none (everybody sees everybody: worst case)' if a.interest_radius <= 0 else f'{a.interest_radius:.0f} m'}. "
          f"Payload per update: {a.data_bytes} B.", "",
          f"**Sustained: {sustained} players** — {verdict}", "",
          "| players | handoffs acked | crossings | zone queries | still in the world | entities served (incl. mid-handoff dups) | tick p99 (ms) | over budget | slowest phase (p99) | generator rate |",
          "|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|"]
    for r in rows:
        if r.get("skipped"):
            md.append(f"| {r['players']} | skipped: {r['skipped']} |||||||||")
            continue
        md.append(f"| {r['players']} | {r['handoffs_acked']} | {r['crossings']} | {r['queries']} | "
                  f"{r['self_ok']}/{r['players']} | {r['entities_served']} "
                  f"| {r['tick_p99_ms']} | {r['overrun_ratio']*100:.2f}% | {r['slowest_phase']} ({r['phase_p99_ms'].get(r['slowest_phase'], 0)} ms) "
                  f"| {r['achieved_ratio']*100:.0f}% |")
    text = "\n".join(md) + "\n"
    print(text)
    with open(os.path.join(a.out, "summary.md"), "w") as f: f.write(text)
    with open(os.path.join(a.out, "results.json"), "w") as f:
        json.dump({"sustained": sustained, "verdict": verdict, "stages": rows}, f, indent=1)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f: f.write(text)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
