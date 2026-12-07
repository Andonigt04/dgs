# A key a player was never handed (keys from the login)

- **Date:** 2026-09-07
- **Component:** client, login
- **Found by:** see below (moved verbatim from the README)

Every key in the system came from the environment. For a node an operator starts that is right; for a
**player** it is not, and the per-session key is the case that makes it obvious: it exists so that what
one player says about themselves is not readable by the player standing next to them, which a value
baked into `DGS_UDP_SESSION` before the process starts — and shared with everyone who can read the unit
file — does not achieve.

The login response is where a key belongs, and it was being thrown away: `Client::connect` checked the
status code and ignored the body. So the honest description of per-session keys was "the mechanism
works, the plumbing to the front door does not exist".

It exists now. `DGS::setUdpSessionKey` takes a key at runtime and is consulted **before** the
environment, `Client::applyLoginKeys` reads the login response, and a client adopts **two**: the group
key, because the zone seals its broadcast once for everybody and a client that cannot open it is deaf,
and its own session key for what it sends. Either may be absent — a login that hands out nothing leaves
the client exactly where it was.

`client_world_e2e` now runs its entire exchange on an encrypted plane with **no key in the client's
environment**, which is only possible if the adoption works. Its counter-proof forgets the keys
mid-run:

| | |
|---|---|
| keys from the login | the neighbour 20 m away is seen, the one 4 km away is not |
| the same client, keys forgotten | **0 uuids heard** |

> The token is still ignored: nothing downstream asks for one. And `DGS_UDP_KEY` remains the fallback
> for a client that was issued nothing, which is what keeps a plain deployment working.
