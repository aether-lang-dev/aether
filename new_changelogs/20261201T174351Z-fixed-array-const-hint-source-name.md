- **A `const` holding an array literal without brackets on its name is
  refused naming the name as written.** Declared in an imported module,
  the refusal's spelling of the declaration to write used the merged C
  name, `const tables_PRIMES[] = [...]` for a module that wrote
  `const PRIMES = [...]`; it now says `const PRIMES[] = [...]`.
