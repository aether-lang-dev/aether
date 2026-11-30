- **A core reaches every sender's channel while one of them floods it.** A
  core's pass over the channels its senders write ends once it has taken a
  batch (512 messages), and a channel holds up to 1023. Every pass started
  at the first channel, so a sender on a low core that kept more than a
  batch queued for the core kept every pass from the channels after it,
  main's (the last) among them: a message from main to an actor of that
  core waited until the flood stopped. A pass that takes a whole batch now
  has the next start at the channel after the one it stopped in. Each
  sender's order is kept.
