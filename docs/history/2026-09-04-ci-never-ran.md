# Running the CI without a runner

- **Date:** 2026-09-04
- **Component:** CI (ci.yml, tsan)
- **Found by:** see below (moved verbatim from the README)

The workflow had never executed. Not "was failing" — had never run at all, so every claim in it was
untested. It cannot be pushed from here, but it can be **executed**: the job's `run:` blocks extracted
from the YAML and played in a clean `ubuntu:22.04` container with a `mongo:7` beside it, which is what
the `services:` block provides.

It failed, and then it was wrong in a second place that only a cross-check found.

**The `build-and-test` job.** It stopped at the mongocxx build:

```
-- Could NOT find PythonInterp (missing: PYTHON_EXECUTABLE)
CMake Error: BUILD_VERSION not specified and could not be calculated
             (Python was not found on the system)
```

Two things came out of that, and they need separating honestly. The Python failure is **my
environment**, not necessarily CI: GitHub's runner image ships Python, so it would probably have passed
there — until the image changed, because the workflow never declared the dependency. It is declared
now, and `-DBUILD_VERSION=3.11.0` removes the need for it entirely. The second is **real**: the job
installed `libmongoc-dev` and `libbson-dev` on every run and mongocxx ignored them —

```
-- No MongoDB C Driver path provided via CMAKE_PREFIX_PATH,
   will download C driver version 1.28.0 from the internet.
```

— so those packages were dead weight, and the C driver CI builds against is **1.28.0**, not the 1.30.2
the local runs used. The packages are gone; the version difference is recorded rather than papered over.

With that fixed the job runs **28/28 in a clean container, with `DGS_REQUIRE_MONGO=1` set and nothing
skipped** — the live-database tests really ran.

**The `tsan` job was broken in eleven places**, and no amount of reading would have shown it. `ctest`
runs every test CMake *registers*, not the ones a job happened to build: it compiled
`head_server_node`, `validador_node` and `stub_rules`, then ran tests that spawn `zone_node`,
`social_node` and `dgs`, plus four test executables it never compiled. Found by parsing `add_test`
out of `CMakeLists.txt` and differencing it against the job's target list — a check that now costs
nothing to repeat.

**And then the pipeline ran for real and found a third thing.** `zone_policy_e2e` failed in the normal
job with `LAYERS 1+2: the breaker reports the fault` — while its own output, four lines above the
FAILED line, showed `[status #2] state=0` during the outage. The assertion sampled the state **once**,
after the window, and the state *oscillates* while the arbiter is mute: the breaker trips (2),
exhausts `CB_MAX_OPEN` and fails open (0), the retry reconnects (1), and it starts again. A single
sample is a coin toss. What the layer promises is that the head **is told** at some point, which is a
property of the stream, so it is measured over the stream now: every status report during the outage
is counted, and at least one must not be "ok". Forcing the zone to always report "ok" turns it red.

> This also corrects something written here earlier. When the same test failed under TSan, that was put
> down to the instrumentation slowdown. It was not — it was this, and the slowdown only changed which
> instant the coin landed on. The exclusion has been removed and the test runs under TSan again.

Once it could run, the TSan job found things, which is the entire point of a job nobody had ever
executed:

- **`thread_pool_test`, in two steps.** TSan reported a *double lock of a mutex* and a data race on
  the barrier's `std::set`. The shared state was three stack locals captured **by reference** into
  tasks running on other threads — correct only because the pool's destructor joins, which is a fact
  about a different file — and the two calls reuse the same stack addresses, so the second call's mutex
  looked like the first call's, still held. Moving the state to the heap removed the address reuse and
  **TSan still reported the double lock**, so the construct was the problem rather than where it lived.
  The barrier never needed a mutex: it is atomics now — take a slot, record the thread, wait for the
  count. Clean under TSan, and the counter-proof still comes back as 1 on a one-worker pool.
- **`Client::pollChats` — a ThreadSanitizer artefact, established rather than assumed.** Four reports:
  a *double lock of a mutex* in `recvLoop` and data races on `m_incomingChats`, with TSan printing
  `mutexes: write M100` on **both** sides — reader and writer hold the same `m_mtx`, which is not
  something TSan reports. It reproduces **5 runs out of 5 on gcc 11** (Ubuntu 22.04) and **0 out of 6
  on gcc 16**, and the mutex TSan names is the one `queryZone` takes around `m_zoneCv.wait_for`.

  Reduced to 25 lines with no bug in them — `unique_lock` + `cv.wait_for` on one thread, `lock_guard` +
  notify on the other — and gcc 11 reports the same double lock. (The first version of that reduction
  had a real race of its own, a plain `bool stop` written unlocked; with that fixed it still reports.)
  The explicit-loop form of `wait_for` reports it too, so it is `wait_for` itself: **TSan loses the
  mutex across its internal unlock/relock, and every later access under it looks unsynchronised.**
  Nothing to fix in the client; the two tests that link `DGS::Client` — `client_e2e` and
  `client_handoff_e2e` — are excluded from the TSan job by name, with that reason written next to the
  exclusion. The second one was checked rather than assumed into the same bucket: run alone under TSan
  in the CI container it comes back **8 OK · 0 FAILED**, with the handoff completing (transfers 2,
  acked 2, promotions 2), and the two warnings are that same `recvLoop` double lock. It is excluded
  because of the instrumentation, not because it is unhappy.
