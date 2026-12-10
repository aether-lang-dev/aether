- **`test_ask_slot_reuse` tells a slow runner from a stall (#4026).** The
  handler's 3000 asks (and the nested 500) ran under the outer ask's default
  5000 ms, and a timeout said nothing about why. The handler now counts each
  inner ask answered with its own reply; after a wrong outer result the test
  waits while that count climbs and fails only if it stops short, naming
  where.
