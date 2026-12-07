# The dgs tool: injection, pkill -f, constant status

- **Date:** 2026-09-04
- **Component:** tools/dgs_cli
- **Found by:** see below (moved verbatim from the README)

343 lines with no test, and the defects were the kind that only show up in front of someone:

- **`dgs logs <name>` was a command injection.** The argument went straight into
  `system("tail -f " + ...)`. Demonstrated: `dgs logs 'x; touch /tmp/pwned'` ran the `touch` and the
  file appeared — in the one binary an operator runs as root during `install`. The name is checked
  against the known nodes now, before it goes anywhere near a shell.
- **`dgs down` used `pkill -f <node>`**, which matches the whole command line, so it kills an editor
  with that file open, a `tail -f logs/zone_node.log`, another `dgs logs zone_node` — and, memorably,
  the shell that ran it, which happened to me while working on this repository. `-x` matches the
  process *name*, which is what "stop the node" means.
- **`dgs status` was a constant.** The same `pgrep -f` over-match, but worse than a `tail` on a log
  file being mistaken for a node: the pattern matched the `sh -c "pgrep -f 'zone_node'"` that the CLI
  had just spawned to ask the question, so **every node was reported running, always, with nothing
  running at all**. A status that says a dead node is alive is worse than no status.
- **the port table was a parallel array indexed by position**, and removing `cache_node` left it one
  entry long: the validator printed the cache's ports, the social node the validator's. It is a table
  of pairs now, so it cannot name one node and print another's ports.
- **`dgs run` announced "standalone up" and returned 0 with every node dead.** A wrong `DGS_BIN_DIR`
  meant every child failed its `execl` and exited 127, and nothing driving the CLI could tell a
  cluster from an empty room.

`tests/cli_test.cpp` runs all of it against the real binary — no root, no cluster, no network — and
each check has its opposite: the injection is refused *and* a known node's log is still printed, so
"refuses" cannot be satisfied by refusing everything. Reverting the fixes turns five of the ten red.

> The status check took two attempts. The first asserted "no zone is reported running", which is a
> claim about the **machine**, not the CLI: it passed alone and failed under `ctest -j4`, where another
> end-to-end test had a real zone up. Rewriting it as "a decoy must not *change* the answer" fixed the
> flakiness and broke the test instead — "nothing changed" is satisfied by a status that always says
> the same thing, which is exactly the bug. It now picks a node that genuinely has no process (asked
> with `ps -C`, which matches the executable name and so cannot match the asking command line) and
> checks the absolute answer.
