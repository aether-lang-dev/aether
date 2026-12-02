- **contrib.quickjs: C on the engine's own values.** `quickjs.raw_function`
  makes a host function whose body is C called with the engine's own
  `this` and arguments (no handles, no arguments array) and a data
  pointer, with a finalizer run at `dispose`; `quickjs.context` gives the
  runtime's `JSContext`. Beside them, in `aether_quickjs.h`, readers that
  run no script code and never throw: `JS_GetFastArray` (a dense Array's
  storage), `JS_GetTypedArrayData` (a typed array's, refusing detached,
  shared and out-of-bounds views), own data properties and lookups read
  from the shape, absences, closures made by a known function's code and
  what they captured, and global lexicals. They let a native fast path
  check every assumption before it stands in for a JavaScript function,
  without reaching into contrib.quickjs's private struct.
