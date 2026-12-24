- **Slices of optionals and of struct pointers: `T?[]` and `*T[]`.** Both
  were parse errors, so a program held optionals or pointers in a `ptr[]`
  and cast each element. They now work in any type position (a parameter, a
  result, a field, a typed local), with literals (`[1, none, 3]`, each
  element wrapped as the optional; `[&a, &b]`), element stores (`xs[1] =
  none`), `xs[i] == none`, `.len`, `for` and `match`. A wrong element (a `P`
  in a `*P[]`, a `string` in an `int?[]`) is refused at the element.
