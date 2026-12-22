- **Extended attributes in `std.fs`.** `fs.getxattr`, `fs.setxattr`,
  `fs.removexattr` and `fs.listxattr` keep small named values with a file or
  directory, in the filesystem, so they survive a rename (a file explorer's
  tags, say). One name works everywhere: it is in the user namespace on Linux,
  FreeBSD, NetBSD and DragonFly; macOS takes it without a leading `user.`; Windows keeps the
  value in an NTFS alternate data stream. They return `(value, KIND_*, msg)`
  like `fs.chmod`, with two new kinds: `KIND_NO_ATTR` (15) for a file without
  the attribute, and `KIND_NOT_SUPPORTED` (16) for OpenBSD and filesystems
  without them. Inside `sandbox.enforce` they go through a descriptor or
  handle the sandbox opened.
- **Text-encoding detection in `std.encoding`.** `encoding.text_detect` names
  the encoding of a sample of a file's bytes (BOM, then the UTF-16/UTF-32
  zero-byte pattern, then UTF-8 validity, then Windows-1252, or `"binary"`).
  `encoding.text_decode` turns UTF-16LE/BE, UTF-32LE/BE, Windows-1252 and
  Latin-1 into UTF-8, with bad bytes as U+FFFD, and `encoding.text_to_utf8`
  does both. A search over a UTF-16 file's raw bytes matched nothing.
- **`os.spawn_detached(prog, argv, env, cwd)`** starts a program and lets it
  go: the call does not wait, and there is no child left to reap. POSIX
  forks twice with `setsid`, so init reaps the program; Windows uses
  `DETACHED_PROCESS`. It returns the program's pid.
