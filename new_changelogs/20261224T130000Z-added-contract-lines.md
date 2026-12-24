- **`--contract-lines` says which contracts cost a check.** `ae check
  --contract-lines file.ae` lists each `requires` and `ensures` as proven at
  compile time or checked at run time, with the reason. `ae build` and
  `aetherc` take it too, and the generated C is the same with it (#4192).
