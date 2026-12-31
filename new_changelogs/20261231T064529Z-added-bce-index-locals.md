- **A local holding an index expression proves what the expression
  proves.** `at = i * 8` under `i < v.len / 8` proves `v[at]`, `v[at + 7]`
  and the record `v[at..at + 8]`, as `v[i * 8 + 7]` already was (found in
  ae3d). The local is bound once, its value calls nothing, and it is
  declared where the loop or guard holds `i` unchanged; declared before the
  loop, or written again, it keeps the check.
