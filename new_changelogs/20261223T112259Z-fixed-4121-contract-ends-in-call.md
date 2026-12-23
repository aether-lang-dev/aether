- **A `requires` or `ensures` clause that ends in a call is followed by the
  function's body (#4121).** With the body's `{` on the next line the parser
  warned it was "parsed as a separate block, not as a trailing closure"; on
  the same line it took the body as the call's trailing closure and the
  function failed to parse. A contract is now parsed as an `if` condition
  is. A call with `{` on the next line outside a contract is still warned
  about. Test: `tests/integration/contract_ends_in_call`.
