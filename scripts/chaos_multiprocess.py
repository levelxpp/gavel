#!/usr/bin/env python3
"""Multi-process chaos test for distributed Gavel: every component is a separate OS process and
failures are real `kill -9`s.

  3 x kestrel-broker   (replicated event log, automatic leader election)
  2 x gavel-server     (replicated coordinators: one leader, one standby)
  3 x gavel-worker     (judging nodes, 2 slots each)

A driver submits programs with known verdicts through whichever coordinator leads, while a
chaos loop SIGKILLs a random coordinator, worker or Kestrel broker every few seconds and
restarts it. At the end every acknowledged submission must have exactly one, correct verdict,
and both coordinators must report identical state.

  sudo python3 scripts/chaos_multiprocess.py [--build build] [--submissions 200] [--kill-every 4]
"""
import argparse
import json
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

PROGRAMS = [
    ("a, b = map(int, input().split())\nprint(a + b)\n", "AC"),
    ("a, b = map(int, input().split())\nprint(a - b)\n", "WA"),
    ("a, b = map(int, input().split())\nprint(a // 0)\n", "RE"),
    ('print("unclosed"\n', "CE"),
]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def http(port, method, path, body=None, timeout=5):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"{}")


class Proc:
    def __init__(self, name, cmd, log):
        self.name, self.cmd, self.log = name, cmd, log
        self.p = None
        self.start()

    def start(self):
        self.p = subprocess.Popen(self.cmd, stdout=self.log, stderr=self.log, start_new_session=True)

    def kill9(self):
        if self.p and self.p.poll() is None:
            os.killpg(self.p.pid, signal.SIGKILL)
            self.p.wait()

    def stop(self):
        if self.p and self.p.poll() is None:
            os.killpg(self.p.pid, signal.SIGTERM)
            try:
                self.p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.kill9()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build")
    ap.add_argument("--problems", default="problems")
    ap.add_argument("--submissions", type=int, default=200)
    ap.add_argument("--kill-every", type=float, default=4.0)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--interval", type=float, default=0.2, help="seconds between submissions")
    args = ap.parse_args()
    random.seed(args.seed)
    root = tempfile.mkdtemp(prefix="gavel-mp-chaos-")
    log = open(os.path.join(root, "processes.log"), "w")
    b = args.build

    kports = [free_port() for _ in range(3)]
    brokers = []
    for i in range(3):
        peers = ",".join(f"{j + 1}@127.0.0.1:{kports[j]}" for j in range(3) if j != i)
        brokers.append(Proc(f"kestrel-{i + 1}", [f"{b}/kestrel-broker", "--host", "127.0.0.1", "--port", str(kports[i]),
                                               "--broker-id", str(i + 1), "--data", f"{root}/k{i + 1}",
                                               "--min-insync", "2", "--replica-lag-ms", "2000",
                                               "--peers", peers], log))
    time.sleep(1.5)
    klist = ",".join(f"127.0.0.1:{p}" for p in kports)
    cports = [free_port() for _ in range(2)]
    coords = []
    for i, name in enumerate("AB"):
        coords.append(Proc(f"coordinator-{name}", [f"{b}/gavel-server", "--host", "127.0.0.1", "--port", str(cports[i]),
                                                   "--workers", "0", "--problems", args.problems, "--lease-ms", "2000",
                                                   "--http-threads", "32", "--work-dir", f"{root}/c{name}",
                                                   "--kestrel", klist, "--id", name], log))
    clist = ",".join(f"127.0.0.1:{p}" for p in cports)
    workers = []
    for i in range(3):
        workers.append(Proc(f"worker-{i + 1}", [f"{b}/gavel-worker", "--coordinator", clist, "--name", f"node-{i + 1}",
                                                "--slots", "2", "--problems", args.problems,
                                                "--work-dir", f"{root}/w{i + 1}", "--first-uid", str(61000 + 100 * i)],
                            log))
    time.sleep(2)

    def submit(src):
        deadline = time.time() + 30
        while time.time() < deadline:
            for port in cports:
                try:
                    st, j = http(port, "POST", "/api/submissions",
                                 {"problem": "a-plus-b", "language": "python", "source": src}, timeout=15)
                    if st == 202:
                        return j["id"]
                except Exception:
                    pass
            time.sleep(0.1)
        return None

    expected, failed_submits = {}, 0
    stop = threading.Event()
    kills = {"coordinator": 0, "worker": 0, "kestrel": 0}

    def chaos():
        while not stop.wait(args.kill_every):
            kind = random.choice(["coordinator", "worker", "kestrel"])
            victim = random.choice({"coordinator": coords, "worker": workers, "kestrel": brokers}[kind])
            victim.kill9()
            kills[kind] += 1
            print(f"  kill -9 {victim.name}", flush=True)
            time.sleep(1.5)
            victim.start()

    t = threading.Thread(target=chaos)
    t.start()
    t0 = time.time()
    for i in range(args.submissions):
        src, want = PROGRAMS[i % len(PROGRAMS)]
        sid = submit(src)
        time.sleep(args.interval)
        if sid is None:
            failed_submits += 1
        else:
            expected[sid] = want
    print(f"submitted {len(expected)} (refused: {failed_submits}) in {time.time() - t0:.1f}s; waiting for verdicts...",
          flush=True)

    def state(port):
        out = {}
        for sid in expected:
            st, j = http(port, "GET", f"/api/submissions/{sid}", timeout=5)
            out[sid] = (j.get("status"), j.get("verdict")) if st == 200 else (None, None)
        return out

    deadline = time.time() + 300
    final = {}
    while time.time() < deadline:
        try:
            final = state(cports[0])
            if all(s == "done" for s, _ in final.values()):
                break
        except Exception:
            pass
        time.sleep(1)
    stop.set()
    t.join()
    time.sleep(3)  # let the standby catch up after the last restart
    wrong = sum(1 for sid, (s, v) in final.items() if s == "done" and v != expected[sid])
    missing = sum(1 for s, _ in final.values() if s != "done")
    other = {}
    for _ in range(20):
        try:
            other = state(cports[1])
            if other == final:
                break
        except Exception:
            pass
        time.sleep(1)
    stats = []
    for p in cports:
        try:
            stats.append(http(p, "GET", "/api/stats")[1])
        except Exception:
            stats.append({})
    print(f"\nprocesses:                 3 kestrel-broker, 2 gavel-server, 3 gavel-worker")
    print(f"kill -9:                   {sum(kills.values())} ({kills['coordinator']} coordinator, "
          f"{kills['worker']} worker, {kills['kestrel']} kestrel)")
    print(f"acknowledged submissions:  {len(expected)}")
    print(f"missing verdicts:          {missing}")
    print(f"wrong verdicts:            {wrong}")
    print(f"coordinators agree:        {'yes' if other == final else 'NO'}")
    for s in stats:
        if s:
            print(f"  {s.get('role')}: judged {s.get('judged')}, epoch {s.get('epoch')}, "
                  f"leases expired {s.get('leases_expired')}, stale results {s.get('stale_results_rejected')}, "
                  f"fenced events {s.get('fenced_events')}")
    for p in workers + coords + brokers:
        p.stop()
    log.close()
    ok = missing == 0 and wrong == 0 and other == final
    if ok:
        shutil.rmtree(root, ignore_errors=True)
    else:
        print("logs kept in", root)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
