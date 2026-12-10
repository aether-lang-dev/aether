- **A message literal kept as a value is refused at the literal (#4018).**
  `a = Add { n: 2 }` compiled with no type, and every use of `a` failed with
  an error about something else (`c ! a`: "`!` requires an optional"). It is
  now an error at the literal naming the message and where a message literal
  goes: a send, a `try_send`, an ask or a reply.
