- **`std.unicode` has `upper`.** It is Unicode's full uppercase mapping, so a
  letter whose capital is two or three letters gets them: `"straße"` becomes
  `"STRASSE"` and `"ﬁn"` becomes `"FIN"`. `string.to_upper` changes only A to Z.
  No locale: a Turkish `i` becomes `I`.
