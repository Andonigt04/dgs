# strncpy past a std::string's buffer

- **Date:** 2026-09-03
- **Component:** client
- **Found by:** review

## Problem
`strncpy(&m_zoneAddr[0], zone.addr, 16)` wrote 16 bytes into a `std::string` holding 9 ("127.0.0.1") — undefined behaviour.

## Cause
Raw copy into a std::string's buffer; the next line already assigned the value properly.

## Fix
Line removed.

## Where
`src/client.cpp` (`applyZone`)
