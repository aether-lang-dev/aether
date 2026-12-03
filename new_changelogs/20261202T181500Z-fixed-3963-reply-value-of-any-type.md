- **`reply v` hands the asker a value of any type.** The reply's C slot came
  from a switch over scalar kinds on each side, and every other kind became an
  int: a struct, a tuple or an optional reply stopped gcc ("aggregate value
  used where an integer was expected"), and an `f32` lost its fraction. Both
  sides now take the value's own C type from one rule. A value that owns a
  string (a struct, a tuple or an optional holding one) is taken for the asker
  and released once by whatever then holds it. `reply Point { x: 1 }` builds
  the struct `Point` when no message of that name exists (#3963).
