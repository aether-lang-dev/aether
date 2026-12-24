- **The build cache sees `lib/aether_manifest.o`.** `ae build` links it
  into every Windows program when it is there, but the cache key did not
  cover it, so a toolchain given the object went on serving programs built
  without it (still in the legacy code page) until the cache was emptied.
