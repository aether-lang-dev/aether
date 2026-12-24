- **A package library's names reach across its modules.** A struct field
  whose type is another module's distinct type came back from
  `ae build --package` as its base, so `light.position = v` was refused with
  "is f32x4: it cannot take a value of type vec3". A default argument that
  calls another module's function (`scale: Vec3 = math.vec3_one()`) was
  dropped, so the call had to give it. Both are now carried (library schema
  1.17), and an importer too old to read them refuses the library.
