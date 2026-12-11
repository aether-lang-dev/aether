- **A fan-out spreads over the cores.** Spawns land on the spawning core, and
  an idle core looked for work only after 5,000 empty passes, at a core that
  had taken 100 queued messages, one actor per look, while a send stepped
  its target inline child after child: a parent's workers ran on its own
  core. A core with two or more actors ready now publishes the count; a
  spinning core asks it to share, and it hands over up to half its ready
  pass between two steps, by the move every migration makes. A send steps
  its target inline once per step of the sender (as Go's `runnext`), and an
  actor moves once nothing it sent is still in a core's queue, told by a
  mark on the actor rather than by the whole core's queues (#3240). Actors
  come from per-thread 256 KB chunks instead of one `_aligned_malloc` each.
  Skynet on Windows: 561 to 322 ns per message (425 without the chunks);
  ping-pong, whose only new work is the inline-step check, 1 to 2 ns slower
  of its 45; fork-join, counting and thread-ring unchanged (#3967).
