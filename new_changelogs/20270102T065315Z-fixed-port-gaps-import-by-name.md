- **In a module, a name imported by name wins over a star written ahead of
  it.** `import p (*)` then `import q (who)` ran p's `who`, with no word of
  it, where a program ran q's. Two selective imports of one name (`import p
  (who)`, `import q (who)`) took the first in silence; a use of the name is now
  the error that two stars give (E0301). Write `p.who()`, or `import q (who as
  q_who)`. Two imports that reach one declaration are no clash.
