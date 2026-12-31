- **`os.executable_path()`: the running program's own path.** Absolute and
  with symlinks resolved, as `(path, "")` or `("", error)`, for a program
  that finds files installed beside it or re-executes itself. Asked of the
  OS on each call, nothing cached: macOS `_NSGetExecutablePath` then
  `realpath`, Linux `/proc/self/exe`, FreeBSD and NetBSD the
  `KERN_PROC_PATHNAME` sysctl with `/proc` as the fallback, Windows
  `GetModuleFileNameW` and the final path of that file, in UTF-8. OpenBSD
  keeps no such path, so there it is `argv[0]` resolved (as a path, or on
  `PATH`): best effort, wrong after a `chdir`. wasm targets give an error.
