- **A value from `x or d`, `x!`, `o ?? d` or an ask is owned once, whatever
  its type.** Only strings were. A struct with a string, a slice, a closure, a
  tuple, a sum or an array leaked once per `or` or `!`, and `a = f() or d` with
  a string local `d` freed it twice.
- **Fixed-size arrays and slices go through `or`, `!`, `??` and an ask.** Many
  of these forms were errors from the C compiler. So were an array-returning
  call given to a function that returns an array, a tuple in a tuple holding an
  array, and a sum's variant assigned in one branch beside the sum in another.
