# The head dumped raw packets to its log

- **Date:** 2026-11-29
- **Component:** head_server_node
- **Found by:** code review

## Problem
A `std::cout << resp.getRawData()` printed binary into the log.

## Cause
A `uint8_t*` is printed as a C string, so it also READ PAST THE BUFFER looking for a NUL that a packet does not have.

## Fix
Line removed.

## Where
`nodes/head_server_node.cpp` (zone query handler)
