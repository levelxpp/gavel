# Gavel

**A sandboxed online judge in C++20, written from the raw Linux syscalls up.** It compiles and runs untrusted C++ and Python submissions in its own sandbox (namespaces, `pivot_root`, seccomp-BPF, rlimits, privilege drop), checks them against test cases, and returns Codeforces-style verdicts over a small HTTP API with a web UI.

No Docker, no `isolate`, no `nsjail`, no third-party libraries: the sandbox, the JSON parser, the HTTP server and the test framework are all in this repo.

```
$ gavel-judge --problem a-plus-b --lang cpp examples/ab_wa.cpp
WA - Wrong Answer  (2/6 tests, 3 ms, 3.5 MB)
  test 3: token 1: expected '1999999999999', got '2147483647'
  test 1    AC        3 ms      3.5 MB
  test 2    AC        2 ms      3.5 MB
  test 3    WA        2 ms      3.5 MB  token 1: expected '1999999999999', got '2147483647'

$ gavel-judge --problem fib-mod --lang cpp examples/fib_naive.cpp
TLE - Time Limit Exceeded  (4/7 tests, 999 ms, 3.5 MB)
```

## Highlights

| | |
|---|---|
| **Sandbox** | New PID, mount, network, IPC and UTS namespaces; a fresh tmpfs root built with read-only bind mounts and `pivot_root`; `/proc` with `hidepid=2`; private `/tmp`; minimal `/dev` |
| **Privileges** | Root mode: a dedicated uid per worker (60000+i). Rootless mode: user namespace, all capabilities and the bounding set dropped, securebits locked. Always `no_new_privs` |
| **Syscall filter** | seccomp-BPF denylist (ptrace, mount, unshare/setns, sockets, bpf, io_uring, keyring, kexec, modules, new mount API, namespace-creating `clone` flags, x32 and foreign-arch syscalls...) |
| **Limits** | CPU time, wall time (pidfd watchdog), memory (`RLIMIT_AS`), processes, output size, open files, no core dumps |
| **Accurate measurement** | CPU from `wait4` rusage; memory is the program's own peak RSS (`VmHWM`), read at a ptrace exit-stop; static arrays bigger than the limit are detected from the ELF headers |
| **Verdicts** | AC, WA, TLE, MLE, RE, OLE, CE, IE. Checkers: exact tokens, line-by-line, floating point with tolerance |
| **Service** | HTTP/1.1 server, bounded submission queue with backpressure (HTTP 503), worker pool, live stats, web UI |
| **Distributed judging** | Worker nodes (`gavel-worker`) pull jobs from a coordinator over HTTP with long-polling; lease-based fault tolerance (expired leases re-queued) and fencing tokens, so every submission gets exactly one verdict even when nodes crash mid-job |
| **No single point of failure** | Coordinators keep all state in a replicated event log on [Kestrel](https://github.com/levelxpp/Kestrel) (the author's Kafka-style log); a standby takes over automatically, deposed leaders are fenced by the log itself. Survives `kill -9` of coordinators, workers and log brokers |
| **Quality** | 49 tests including a hostile-code suite; clean under ASan, UBSan and TSan; passes in both root and rootless mode; CI on GitHub Actions |

## Performance

On a 2-core cloud VM (2 judge workers):

| Workload | Result |
|---|---|
| Sandbox start-to-exit overhead (`/usr/bin/true`) | **~6 ms** per run (namespaces + mounts + seccomp + exec) |
| Python A+B, 6 tests each, 16 concurrent clients | **12.4 submissions/s** (~74 sandboxed runs/s), p50 1.26 s, p99 1.53 s, 200/200 AC |
| C++ A+B, 16 concurrent clients | 1.5 submissions/s, bound by `g++ -O2` (~1.3 s per compile) |

Reproduce with `gavel-server` plus `gavel-bench --count 200 --concurrency 16 --lang python --file examples/ab_ac.py`.

## Distributed judging

One `gavel-server` acts as the coordinator (with `--workers 0` it judges nothing itself); any
number of `gavel-worker` nodes pull work from it:

```bash
./build/gavel-server --port 8080 --workers 0 &
./build/gavel-worker --coordinator 127.0.0.1:8080 --name node-1 --slots 2 &
./build/gavel-worker --coordinator 127.0.0.1:8080 --name node-2 --slots 2 &
```

- **Pull, not push.** Each worker slot long-polls `POST /api/workers/lease` and gets one job;
  a busy or slow node simply asks less often, so load balances itself. A node only receives
  problems it has locally.
- **Leases.** A leased job expires unless the node renews it (`/api/workers/renew`, every
  lease/4). When a node crashes, hangs or is cut off, the coordinator puts its jobs back at the
  front of the queue; after 3 lost leases a submission gets IE instead of looping forever.
- **Fencing tokens.** Every lease carries a new token, and `/api/workers/result` accepts a
  verdict only with the job's current token (HTTP 409 otherwise). A worker that was presumed
  dead and comes back late cannot overwrite or duplicate a verdict: exactly one per submission.
- `/api/stats` reports remote workers, leases granted and expired, and stale results rejected;
  each submission records which node judged it and how many attempts it took.

**Crash test** (`gavel-chaos`, one 2-vCPU VM): a coordinator and 3 nodes × 2 slots judge 300
Python submissions with known verdicts (AC/WA/RE/CE/TLE) while a random node is killed mid-job
every 3 s and replaced:

| Metric | Result |
|---|---|
| Node crashes | 10 |
| Leases granted / expired and re-queued | 321 / 21 |
| Late results rejected by fencing | 1 |
| Submissions with exactly one verdict | **300 / 300** |
| Wrong or missing verdicts | **0** |

## Replicated coordinators (no single point of failure)

With `--kestrel`, a coordinator keeps **no state of its own**: every change (a submission, a
verdict, a leadership claim, a heartbeat) is appended to a Kestrel topic with `acks=all`, and
applied only when read back from the log. State = deterministic replay of the log, so any number
of coordinators hold identical copies, and a new one rebuilds everything from the log.

```bash
./build/kestrel-broker --port 9101 --broker-id 1 --data k1 --min-insync 2 --peers 2@127.0.0.1:9102,3@127.0.0.1:9103 &
./build/kestrel-broker --port 9102 --broker-id 2 --data k2 --min-insync 2 --peers 1@127.0.0.1:9101,3@127.0.0.1:9103 &
./build/kestrel-broker --port 9103 --broker-id 3 --data k3 --min-insync 2 --peers 1@127.0.0.1:9101,2@127.0.0.1:9102 &
K=127.0.0.1:9101,127.0.0.1:9102,127.0.0.1:9103
./build/gavel-server --port 8081 --workers 0 --kestrel $K --id A &
./build/gavel-server --port 8082 --workers 0 --kestrel $K --id B &
./build/gavel-worker --coordinator 127.0.0.1:8081,127.0.0.1:8082 --slots 2 &
```

- **Leader election through the log.** A coordinator that sees no event from the leader for
  `failoverMs` appends a `claim` with the next epoch. The log is totally ordered, so the first
  claim wins and every coordinator agrees on it without extra messages.
- **Log-based fencing.** Every event carries its author and epoch; replay ignores events from
  anyone but the current leader. A deposed leader that is still running (paused, partitioned)
  cannot change state: `submit()` waits until its own event is replayed, sees it fenced, and
  answers `503` instead of a `202` for a submission that would never be judged.
- **Durable acknowledgements.** `202` is returned only after the submission is replicated and
  replayed, so an acknowledged submission survives any single crash.
- **Standbys** serve `GET` requests from their replica of the state and answer writes with
  `503 {"leader": "host:port"}`; workers and clients follow the hint. On takeover, jobs the old
  leader had leased are re-queued; their late results carry old-epoch tokens and are rejected.
- Submission ids are log offsets + 1: unique across all coordinators ever.

**`kill -9` test** (`scripts/chaos_multiprocess.py`, all on one 2-vCPU VM): 3 `kestrel-broker`,
2 `gavel-server` and 3 `gavel-worker` processes; a random one is SIGKILLed every 4 s and
restarted while 400 submissions with known verdicts are judged:

| Metric | Result |
|---|---|
| `kill -9` | 17 (8 coordinators, 6 workers, 3 Kestrel brokers) |
| Acknowledged submissions | 400 |
| Missing or wrong verdicts | **0** |
| Coordinator epochs (leader changes) | 7 |
| Both coordinators' state identical at the end | yes |

Limits: the log is never compacted (a restarted coordinator replays it from the start), and the
test runs all processes on one machine (separate processes, real SIGKILLs, loopback network).

## How a submission is judged

```
POST /api/submissions ──► bounded queue ──► worker i (own scratch dir, uid 60000+i)
                          (full → 503)            │
                                                  ▼
                               compile in sandbox (writable /box, 15 s CPU, 1 GB)
                                                  │  error → CE
                                                  ▼
                               ELF check: static data > memory limit → MLE
                                                  │
                                                  ▼
                        for each test: run in a fresh sandbox (read-only /box)
                           exit 0 → checker → AC / WA
                           CPU or wall limit → TLE,  RLIMIT_FSIZE → OLE
                           signal / non-zero exit → RE (or MLE if it ran out of memory)
                                                  │
                                                  ▼
                        GET /api/submissions/{id} → verdict, time, memory, per-test results
```

## Inside the sandbox

`runSandboxed()` (in `src/sandbox.cpp`) does this for every compile and every test:

1. **Parent (the judge):** prepares every string, path and the BPF program in advance, opens the I/O files, then calls `clone()` with `CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_PIDFD` (plus `CLONE_NEWUSER` when not root). In rootless mode it writes `uid_map`/`gid_map` and only then lets the child continue.
2. **PID 1 (sandbox init):** makes all mounts private, mounts a 16 MB tmpfs as the new root, bind-mounts `/usr`, `/lib*`, `/bin` read-only, exposes only `ld.so.cache`, `localtime` and `alternatives` from `/etc`, binds `/dev/null`, `zero`, `random`, `urandom`, mounts `/proc` with `hidepid=2` and a private `/tmp`, then `pivot_root`s, detaches the old root and remounts `/` read-only. It becomes non-dumpable, sets the hostname to `gavel` and changes to `/box`.
3. **PID 2 (the program):** redirects stdin/stdout/stderr, marks every other fd close-on-exec, sets rlimits, drops capabilities (and switches to the worker's uid in root mode), sets `RLIMIT_NPROC` after the uid switch, `no_new_privs`, installs the seccomp filter, and calls `execve`.
4. **Watching:** the parent `poll`s the pidfd until the wall-clock deadline and then `SIGKILL`s PID 1. That kills the whole PID namespace, so forked or background processes cannot outlive the run. Init traces the program for one event only (`PTRACE_EVENT_EXIT`) so it can read the program's own peak memory before the address space is gone.

### Bugs worth knowing about (found by the tests)

* **Deadlock after `clone()` in a multithreaded process.** The sandbox child is cloned from a judge that runs many threads. glibc's `fork()` and `setresuid()` take internal locks and broadcast to "all threads" that no longer exist in the child, so if another thread held such a lock at clone time, the child hung forever (seen as a TLE with 1 ms of CPU in about 1 of 20 concurrent runs). Fixed by using raw syscalls only in the child; `sandbox_is_safe_to_start_while_other_threads_churn` reproduces the old bug.
* **`ru_maxrss` overstates memory.** It includes pages inherited from the judge before `execve`. Under ASan (about 180 MB of judge RSS) a plain segfault was misreported as MLE. Fixed by reading `VmHWM` at a ptrace exit-stop.
* **Rootless race.** Becoming non-dumpable makes `/proc/<pid>/uid_map` root-owned, so doing it before the parent wrote the map caused random `EOVERFLOW` failures. Now it happens after the map is written, and a failed map write is reported instead of ignored.
* **Python ignores `SIGXFSZ`.** It just gets `EFBIG`, so the output limit is also detected from the output file size.
* **`RLIMIT_CPU` has 1-second granularity.** The soft limit is rounded up and the verdict uses the measured CPU time.

## Security model and honest limits

The sandbox is a defence-in-depth design, but it is a student project, not a hardened production judge:

* **Memory is limited with `RLIMIT_AS` (virtual memory), not a memory cgroup.** That is strict for runtimes that reserve large virtual areas, and it limits each process rather than the sandbox as a whole. Memory cgroups (v2) would be the next step; the machine this was built on only had cgroup v1.
* **The seccomp filter is a denylist,** which is easier to keep compatible with g++ and Python than an allowlist but safer only as long as the list is complete.
* **The kernel is shared.** A kernel exploit escapes any namespace sandbox; gVisor or a VM per worker would be needed against that.
* **No disk quota on `/tmp`** beyond the 64 MB tmpfs size, and no per-user rate limiting on the API.
* **Linux only** (namespaces and seccomp). On macOS or Windows, use the Docker image. The Dockerfile is provided but was not built in the development environment, which had no Docker daemon.

## Build and run

Requirements: Linux 5.3+ (pidfd), g++ 11+ or clang 14+, CMake 3.16+, and Python 3 for the sample problems and the Python language.

```bash
python3 scripts/make_sample_problems.py          # creates problems/ (a-plus-b, array-sum, fib-mod, circle-area)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

sudo ./build/gavel_tests                          # 49 tests (root mode)
./build/gavel_tests                               # rootless mode, needs unprivileged user namespaces

sudo ./build/gavel-server --port 8080             # then open http://127.0.0.1:8080
```

On macOS / Windows:

```bash
docker build -t gavel .
docker run --rm -p 8080:8080 --privileged gavel   # --privileged lets Gavel create its own sandbox
```

### Tools

| Binary | What it does |
|---|---|
| `gavel-run` | Run one command in the sandbox: `gavel-run --time-ms 1000 --mem-mb 256 -- /usr/bin/python3 /box/x.py` |
| `gavel-judge` | Judge a file from the command line: `gavel-judge --problem fib-mod --lang cpp examples/fib_fast.cpp` |
| `gavel-server` | The HTTP service and web UI |
| `gavel-bench` | Load generator: throughput, latency percentiles, verdict counts |
| `gavel-worker` | Remote judging node that pulls jobs from a coordinator |
| `gavel-chaos` | Distributed crash test: kills worker nodes mid-job and checks every verdict |
| `kestrel-broker` | Vendored Kestrel broker (`third_party/kestrel`), the coordinators' replicated log |

### API

| Method and path | Description |
|---|---|
| `GET /` | Web UI |
| `GET /api/problems`, `GET /api/problems/{id}` | Problem list and statement |
| `GET /api/languages` | Available languages (`cpp`, `python`) |
| `POST /api/submissions` | `{"problem": "a-plus-b", "language": "cpp", "source": "..."}` → `202` with an id; `400` for bad input; `503` when the queue is full |
| `GET /api/submissions/{id}` | Status (`queued` / `judging` / `done`), verdict, time, memory, per-test results, compiler output |
| `GET /api/stats` | Queue length, workers, verdict counts, latency p50/p99 |
| `GET /api/health` | Liveness |
| `POST /api/workers/lease`, `/renew`, `/result` | Worker-node protocol (long-poll lease, lease renewal, fenced result) |

### Adding a problem

```
problems/my-problem/
  problem.json      {"title": "...", "time_limit_ms": 1000, "memory_limit_mb": 256, "checker": "tokens"}
  statement.md
  tests/1.in  tests/1.out  tests/2.in  tests/2.out ...
```

Checkers: `tokens` (whitespace-insensitive), `lines` (line by line, trailing spaces ignored), `float:1e-6` (absolute or relative error).

## Tests

```
tests/test_json.cpp      parser, escapes, unicode, depth limit, malformed input
tests/test_checker.cpp   tokens / lines / float checkers, problem loading and validation
tests/test_sandbox.cpp   hostile code: escape attempts, network, read-only filesystem, blocked syscalls,
                         CPU / wall / memory / output limits, fork bomb, orphaned processes,
                         starting sandboxes while other threads churn
tests/test_judge.cpp     every verdict, end to end with the programs in examples/
tests/test_service.cpp   HTTP API, input validation, 413 on huge bodies, backpressure, 18 concurrent clients
tests/test_replicated.cpp   one leader and a mirroring standby that serves reads, coordinator failover
                         losing no submission, a frozen ex-leader fenced, state rebuilt from the log
tests/test_distributed.cpp  remote nodes judging everything, a node crashing mid-job (jobs re-queued,
                         each judged once), a late result fenced with 409, giving up after 3 lost
                         leases, nodes only receiving problems they have
```

`examples/evil_escape.cpp` tries to read host files, write outside `/box`, open sockets, fork, `ptrace` and kill PID 1, then prints the right answer. It gets AC, because every attack fails.

## Project layout

```
include/gavel/   sandbox.h  judge.h  problem.h  service.h  remote_worker.h  event_log.h  http.h  json.h
src/             sandbox.cpp (namespaces, mounts, seccomp, limits)   judge.cpp (compile, run, verdicts)
                 problem.cpp (loader, checkers)   service.cpp (queue, workers, leases, API)
                 remote_worker.cpp (worker node)   event_log.cpp (Kestrel log)   http.cpp   json.cpp   webui.cpp
third_party/     kestrel (vendored from github.com/levelxpp/Kestrel)
tools/           gavel_run.cpp  gavel_judge.cpp  gavel_server.cpp  gavel_bench.cpp  gavel_worker.cpp  gavel_chaos.cpp
tests/           test framework and the suites above
examples/        AC / WA / TLE / MLE / RE / OLE / CE / hostile submissions
scripts/         make_sample_problems.py   chaos_multiprocess.py
```

## License

MIT © 2026 Anany Porwal
