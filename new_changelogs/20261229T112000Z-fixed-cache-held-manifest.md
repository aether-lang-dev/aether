- **Windows: a build's dependency list is not lost to a virus scanner.** `ae`
  writes the list to a file of its own and moves it into the cache once the
  program is built. Windows refuses that while another process has the file
  open, as a scanner or an indexer does for a moment, and the next build of
  the source then missed the cache. The move, and that of a program into the
  cache, is tried again for up to two seconds.
