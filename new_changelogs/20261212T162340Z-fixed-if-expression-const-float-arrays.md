- **An if-expression over float array constants keeps its element type.**
  `c = if hit { A } else { B }`, with `A` and `B` module-level
  `const A[] = [0.5, ...]`, warned "unresolved type in codegen, defaulting
  to int", declared `int c[3]` and copied the doubles' bytes into it, so
  `c[1]` read 1071644672. The early inference pass ran before the constants'
  elements were typed and left an array of an unknown element, which the
  if-expression and the local kept. Both now take the element their
  initializer has once it is known. Int array constants read right before
  only because `int` was the fallback. Low Water's GAPS.md row 11.
