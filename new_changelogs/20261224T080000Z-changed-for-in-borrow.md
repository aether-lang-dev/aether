- **`for w in words` over slices no longer takes and gives back a reference on
  every step when the loop only reads `w`.** The container keeps the element
  alive, so `w` borrows it. A loop that calls a function, or stores anything
  but a number, takes a reference as before (#4188).
