- **An ask whose reply's first field is a struct gives the asker that
  struct.** The checker typed `q = b ? Get {}` as the struct while the
  generated C read the field as an int, so gcc stopped with "type mismatch in
  conditional expression". The field is now read whole, as the struct the
  reply message declares, on both the statement-expression and the C11 path.
  A struct holding a string is the asker's once taken out of the reply, as a
  struct a call returns is: a local, an argument, a discarded value, a
  literal's field and the value of `v, err = b ? Get {}` each reclaim it once,
  and the pair form no longer leaked a reply's closure either (#3958).
