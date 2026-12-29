- **`ae lib-info libfoo.so` reads the library in the current directory.** On
  Linux a name with no directory was looked up in the system loader's search
  path, so it was reported as not there unless written `./libfoo.so`.
