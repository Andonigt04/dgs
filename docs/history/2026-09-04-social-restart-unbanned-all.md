# Restarting the social node unbanned every account

- **Date:** 2026-09-04
- **Component:** social_node, persistance_node
- **Found by:** review

## Problem
A restart of the social node unbanned every account, dissolved every guild and forgot every friendship: a moderator's decision undone by an operator restarting a process.

## Cause
Two halves: `SocialState` was a plain local variable in the social node, and its write-through was discarded by the persistence node, which understood only entities (`tryUnpackEntityTransfer` refused the social deltas and the loop moved on).

## Fix
Persistence stores the social plane: one document per fact, upserted (no read-modify-write, no lost-update race). Stored: guild membership with rank, friendships, account state (ban deadline, reason, permissions). NOT stored: parties (session-scoped by design) and SOCIAL_ZONE_UPDATE (routing, not state).

The social node restores it on start-up, applied once through the SAME handlers as live deltas (no second implementation of the rules). It does not accept subscribers before the restore lands — otherwise it replays an EMPTY state ("nobody is banned") and applies live deltas with persistence not yet connected, losing those writes (both measured: the ban reached neither the database nor the subscriber). The wait is bounded: past the deadline the node serves and says its state may be incomplete. The epoll wait during restore is bounded too (with `-1` a node nobody talks to would never restore).

## Where
`nodes/social_node.cpp` (restore in `main`), `nodes/persistance_node.cpp` (social plane section)
