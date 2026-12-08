- **`ae init` refuses a name it cannot write safely.** The name went
  unchecked into `aether.toml`'s strings and into the string the starter
  program prints: a `"` broke both files, `${...}` put an interpolation
  into the starter program, a `/` made nested directories, and an empty
  name wrote `aether.toml` at the file system root. A name is now ASCII
  letters, digits, `-` and `_`, starting with a letter, and not a device
  name Windows reserves (`con`, `nul`, `com1`, ...), and nothing is made
  for one that is not. The project no longer claims the MIT license for
  its author (the `license` line is a comment to fill in), its
  `.gitignore` drops `aether.lock`, which nothing writes, and `ae test`
  with no tests says what a test file is named.
