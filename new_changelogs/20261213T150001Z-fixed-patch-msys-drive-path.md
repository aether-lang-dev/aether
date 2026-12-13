- **A `[patch]` path in the MSYS spelling works with the native `ae.exe`.**
  `/c/Users/...` and `/cygdrive/c/Users/...` in aether.toml's `[patch]` were
  read as `\c\Users` on the current drive and the override was refused as
  missing; they are read as `C:/Users/...` now. Any other path starting `/`
  that does not exist is refused with a hint to write it as `C:/...`.
