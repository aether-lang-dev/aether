- **`import m (Job as Work)` renames structs and enums.** Only functions and
  constants could be imported under another name.
- **A local named as an imported constant is the local.** After `import m
  (SIZE)`, `SIZE = 7` was ignored and the program went on reading the module's
  value. The name is the constant until the function assigns it.
- **`count += 1` works on a module's own variable.** It was an undefined name
  once the module was imported; `count = count + 1` was not.
