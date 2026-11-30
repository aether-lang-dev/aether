- **A core puts a run of one actor's messages into its mailbox straight
  from the channel they came in by (#3867).** Every message from another
  core or from main was copied out of the channel into the core's batch
  and then from the batch into the mailbox. While the batch holds nothing,
  the runs at a channel's head now go from the channel's slots into their
  mailboxes, the core stepping an actor to make room as before; a message
  the batch has a rule for (a dead actor, another core's, one with a thread
  of its own, one behind an overflow) still goes the batch's way. Each
  sender's order is kept. An ask in the middle of such a run is relieved
  as before (#3197), and better: the rest of the run is still in the
  channel, in order, and the relief takes it and what is behind it, where a
  message behind an asking actor's batched ones used to wait for the ask to
  end. A taken message is out of the channel for every thread that looks
  (a channel keeps the consumer's own index beside the head it gives back),
  and a run gives its slots back every eighth of the channel. A pass's runs
  take only what a channel held when the core came to it: what comes in
  while they step waits for the next pass, and the pass goes on to the
  other channels, also when an ask's relief during a run takes past what
  the core looked at and the producer fills the channel again behind it
  (the look counts the channel's takes). Read again after every step, the core's own channel
  gave a pass each self-send of an actor whose sends to itself were queued
  there behind a message from main, and the pass never came to main's
  channel: the actor never got the message (test_actor_self_send hung).
  bench-core on
  Windows (i7-13700K, MinGW, interleaved, a machine in use): fanin_8_actors
  19 to 30% faster; fanin_main_burst, the send rows and the cross-language
  counting, fork-join, ping-pong, skynet and thread-ring benchmarks
  unchanged within their noise.
