- **A replied value is released once in every shape that uses it.** Three or
  more names after an ask destructure a tuple reply, and each name owns its
  part; two names stay the reply and the reason no reply came, a tuple reply
  whole in the first. A `*StringSeq` reply is the asker's, bound, returned or
  passed on (#3963).
