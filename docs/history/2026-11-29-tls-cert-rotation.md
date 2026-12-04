# Nodes kept serving expired certificates

- **Date:** 2026-11-29
- **Component:** network (TLS)
- **Found by:** review of cert-manager rotation

## Problem
A node kept presenting the certificate it started with until it EXPIRED, then every new handshake failed — while cert-manager had renewed the files hours before.

## Cause
The TLS context was built ONCE.

## Fix
Files are re-checked on every `accept`/`connect` (three `stat`s); a change rebuilds the context. A half-rotated pair does not load and the old context is kept. Established sessions are unaffected.

## Guarded by
`tls_test` phases H, I (with counter-proofs)

## Where
`src/network.cpp` (TLS context)
