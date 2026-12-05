- **Android cross builds work with Zig 0.17.** For `--target=*-linux-android`,
  `ae` hands Zig a libc paths file. Zig 0.17 refused it (`missing field:
  darwin_sdk_dir`, then `cc_dir may not be empty for linux`), so every
  Android build failed. The file now names bionic's crt directory as the
  `gcc_dir` too, where crtbegin and crtend sit, and carries an empty
  `darwin_sdk_dir`; Zig 0.16.0, the pinned release, reads it as before. The
  Android case of `emit_lib_keeps_main`, which runs when `AETHER_SYSROOT`
  holds an Android sysroot, was also missing `--with=extern` and failed
  under any Zig; it passes now.
