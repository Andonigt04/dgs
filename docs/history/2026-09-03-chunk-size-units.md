# chunkSize documented as km, used as metres

- **Date:** 2026-09-03
- **Component:** game_module ABI, stub_rules
- **Found by:** writing the stub module

## Problem
A test stub that followed the header (km, ×1000) would measure something different from the real module.

## Cause
The ABI header documented `chunkSize*` in km; the real module (`default_rules.cpp`) uses metres: `chunkX * chunkSizeX + pos`.

## Fix
Documented as metres; the stub follows the real module.

## Where
`include/dgs/game_module.h`, `tests/stub_rules.cpp`
