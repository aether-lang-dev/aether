- **Windows temporary names do not repeat within a process.**
  `fs.make_temp_file` and `fs.make_temp_dir` under an enforce block drew
  each name's four hex digits at random, so a name deleted at once could be
  drawn again later in a burst. The names now come from one process-wide
  sequence, started from the process id and the tick count, as
  `GetTempFileName` makes them: no name repeats before all 65,536 have been
  asked for (#4036).
