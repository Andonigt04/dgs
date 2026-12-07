# Each chat channel where its audience lives

- **Date:** 2026-09-07
- **Component:** zone_node, social_node
- **Found by:** see below (moved verbatim from the README)

Chat had one route — the head, to everybody — and now it has three, chosen by the only thing that can
choose: **who is allowed to hear it**.

| channel | served by | because |
|---|---|---|
| `LOCAL` | `zone_node` | it is the only process that knows who is NEAR you, and it computes exactly that every tick for the entity broadcast |
| `GUILD` | `social_node` | it is the only one that knows who is in your guild |
| `TRADE`, `GLOBAL` | `social_node` | nothing spatial about them |

The split is what keeps both sides simple: **a zone never learns what a guild is, and the social node
never learns where anybody stands.** Proximity chat rides the player's existing UDP link to their zone,
sealed like everything else on that plane, filtered by the same `INTEREST_RADIUS_M` as the world, and
checked against the ban list the zone already keeps for movement. Nothing had to grow a subscription
model.

`CHAT_LOCAL` had been implemented by **nobody**: the social node returned early for it — "the owning
zone emits it" — and `zone_node` contained no mention of chat at all. Measured now, from a real client
through a real zone: the neighbour 20 m away hears it, the player 4 km away hears **0**.

And guild chat was going to **every player online**, which is not a bandwidth question but a privacy
one. It now reaches guild members only, and `social_e2e` — which had pinned the leak, asserting that a
stranger received a guild message sent into a guild that did not exist — pins the opposite, with the
counter-proof that a global message from the same sender still reaches that same stranger.

> How the node knows who is who: from the chat a connection sends, because that already carries the
> sender's uuid. No new packet, no new protocol. The cost is written under **What is missing**: a
> player who has only listened is unknown, and is therefore not sent their guild's conversation.
