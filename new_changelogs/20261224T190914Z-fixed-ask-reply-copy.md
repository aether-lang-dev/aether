- **An ask reports an out-of-memory error if the runtime cannot copy the
  reply.** Previously, `value, err = actor ? Msg {}` could return the zero
  value with an empty error. The handler may already have updated its state
  when this happens.
