- **`fs.stat`'s error says why.** It was "stat failed" whatever the cause;
  it is now "stat failed: Not a directory", "stat failed: No such file or
  directory" and so on (the system's own text on Windows). The kind slot is
  as before, so code branching on `KIND_*` is unaffected; like `fs.read`'s,
  the message is borrowed until this thread's next failed stat.
