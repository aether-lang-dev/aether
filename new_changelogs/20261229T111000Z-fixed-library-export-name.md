- **A library publishes a function under the name it was written with.** One
  that shares its name with a std library C function (`free`, `exit`) was
  published as `aether_ae_free` and listed as `ae_free`; it is `aether_free`
  and `free`, as documented. A C host that linked `aether_ae_free` has to use
  the documented name. A function named with a C keyword (`typeof`, `alignof`)
  now compiles.
