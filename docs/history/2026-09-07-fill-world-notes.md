# fill_world: what it taught by being wrong first

- **Date:** 2026-09-07
- **Component:** tools/fill_world
- **Found by:** see below (moved verbatim from the README)

Two things it taught, both by being wrong first:

- **A crosser dropped in the middle of a 1 km chunk needs 83 seconds to reach the edge.** Twenty
  seconds of recording, not one handoff. They start `FILL_CROSS_START_M` from the border now, and they
  turn around at the far end instead of wrapping — a 7 km jump back to the first chunk is a teleport,
  which is exactly what S1 exists to reject.
- **Re-querying the head at the border produced zero handoffs**, which is how the client bug above was
  found. It announces to the zone it is leaving first.
