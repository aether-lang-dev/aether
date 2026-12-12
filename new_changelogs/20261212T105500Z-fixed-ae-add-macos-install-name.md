- **A binary package `ae add` installs on macOS loads.** A dylib carries
  its own name (its install_name), which its producer's link gave it: aeb
  builds `lib<stem>.so` on every host and stages it under the asset name, so
  the library called itself `@rpath/lib<stem>.so`, a program linked against
  it recorded that name, and dyld looked for a file `ae add` never installed
  (aeb's `itests/ae-add-binary-package-smoke.sh` on macOS). `ae add` now
  names the installed library `@rpath/<stem>.dylib`, the file it installs,
  and signs it again, as `ae build` does after its own rewrite.
- **`ae add` refuses a binary package whose stem is not a plain file name.**
  The stem comes from the fetched `aether.toml` and names the installed
  file, so `binary = "../escaped"` installed the library outside the
  package's directory. Letters, digits, `_`, `-` and `.` are taken, not
  starting with a dot.
