- **A call's slice indexed by an index that calls again is no longer
  released twice.** In `f()[f().len - 1]` (or `f()[g(f())]`, or such a read
  inside a larger expression), the indexed call is evaluated ahead of the
  index, into a temporary the statement releases; the read then wrapped that
  temporary in a second one, without a reference of its own, and both were
  released at the statement's end. Run a few times it trapped in malloc
  ("double free detected in tcache") or, under ASan, reported a
  heap-use-after-free in `aether_slice_unref`; `int[]` and `string[]`
  results alike. Naming the slice first (`a = f()` then `a[a.len - 1]`), a
  literal index, or passing the call to a function that indexes it were
  right, and still are. Regression test:
  `tests/regression/test_slice_call_indexed_by_call.ae`.
