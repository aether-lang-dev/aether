- **A function clause that can never run is a compile error (#4054).** A
  second `pick(x: int)` below a first compiled, and every call ran the first
  while the checker typed the calls by the second. Clauses are tried in
  order, so a clause after one with no pattern or guard is dead; it now gets
  E0400 naming the clause that takes its calls. Clause sets with patterns
  and guards compile as before.
