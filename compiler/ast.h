#ifndef AST_H
#define AST_H

#include <stddef.h>
#include <string.h>
#include <stdarg.h>  /* va_list, for aether_internv */

#include "parser/tokens.h"

typedef enum {
    // Program structure
    AST_PROGRAM,
    AST_MODULE_DECLARATION,
    AST_IMPORT_STATEMENT,
    AST_EXPORT_STATEMENT,
    AST_EXPORTS_LIST,        // top-of-file `exports (a, b, c)` declaration —
                             // children are AST_IDENTIFIER nodes naming the
                             // module's public API. Replaces per-function
                             // AST_EXPORT_STATEMENT for modules using the
                             // Erlang-style list form.
    AST_ACTOR_DEFINITION,
    AST_FUNCTION_DEFINITION,
    AST_FUNCTION_CLAUSE,
    AST_MAIN_FUNCTION,
    AST_STRUCT_DEFINITION,
    AST_STRUCT_FIELD,
    AST_STRUCT_FIELD_UNION,    // Compound field inside `extern struct`:
                               //   field_name: union { sub_fields... }
                               // `value` holds the field name; children are
                               // AST_STRUCT_FIELD / AST_STRUCT_FIELD_UNION /
                               // AST_STRUCT_FIELD_NESTED nodes (the union
                               // members).
    AST_STRUCT_FIELD_NESTED,   // Compound field — a nested struct inside an
                               // extern struct (typically appears inside a
                               // union). Same shape as AST_STRUCT_FIELD_UNION
                               // but emits a `struct { ... }` instead of a
                               // `union { ... }` body.
    AST_C_STRUCT_DEF,          // #891 @c_struct Name { f: type @offset, ... }
                               // A pure-Aether typed overlay over a raw ptr.
                               // `value` = struct name; children are
                               // AST_STRUCT_FIELD nodes whose `bit_width`
                               // carries the byte offset and whose node_type
                               // gives the width. Field access on an
                               // `expr as *Name` value lowers to width-correct
                               // mem_get_*/set_* at the offset (no C struct).
    AST_EXTERN_FUNCTION,      // External C function declaration
    AST_BUILDER_FUNCTION,     // Builder function: block configures first, then function executes
    AST_CONST_DECLARATION,    // Top-level constant: const NAME = value

    // Statements
    AST_BLOCK,
    AST_VARIABLE_DECLARATION,
    AST_TUPLE_DESTRUCTURE,      // a, b = func() — multiple lvalues
    AST_ASSIGNMENT,
    AST_COMPOUND_ASSIGNMENT,  // x += expr, x -= expr, etc.
    AST_IF_STATEMENT,
    AST_WHEN_STATEMENT,        // compile-time `when` / static-if (issue #483)
    AST_FOR_LOOP,
    AST_WHILE_LOOP,
    AST_SWITCH_STATEMENT,
    AST_CASE_STATEMENT,
    AST_RETURN_STATEMENT,
    AST_BREAK_STATEMENT,
    AST_CONTINUE_STATEMENT,
    AST_DEFER_STATEMENT,
    AST_EXPRESSION_STATEMENT,
    AST_MATCH_STATEMENT,
    AST_MATCH_ARM,
    AST_PATTERN_LITERAL,
    AST_PATTERN_VARIABLE,
    AST_PATTERN_STRUCT,
    AST_PATTERN_LIST,
    AST_PATTERN_CONS,
    AST_GUARD_CLAUSE,
    AST_REQUIRES_CLAUSE,       // `requires <expr>` precondition (issue #348)
    AST_ENSURES_CLAUSE,        // `ensures <expr>` postcondition  (issue #348)
    AST_RECEIVE_STATEMENT,
    AST_SEND_STATEMENT,
    AST_SPAWN_ACTOR_STATEMENT,
    AST_STATE_DECLARATION,
    AST_HIDE_DIRECTIVE,        // hide name1, name2  — block named outer bindings in this scope
    AST_SEAL_DIRECTIVE,        // seal except a, b   — block all outer bindings except whitelist
    AST_TRY_STATEMENT,         // try { body } catch e { handler } — cooperative panic recovery
    AST_CATCH_CLAUSE,          // catch name { body }  — attached as child of AST_TRY_STATEMENT
    AST_PANIC_STATEMENT,       // panic("reason") — unwinds to innermost try or actor barrier

    // Actor V2 - Message system
    AST_MESSAGE_DEFINITION,
    AST_MESSAGE_FIELD,
    AST_RECEIVE_ARM,
    AST_MESSAGE_PATTERN,
    AST_PATTERN_FIELD,
    AST_WILDCARD_PATTERN,
    AST_TIMEOUT_ARM,
    AST_REPLY_STATEMENT,
    AST_MESSAGE_CONSTRUCTOR,
    AST_FIELD_INIT,
    AST_SEND_FIRE_FORGET,
    AST_SEND_ASK,
    
    // Expressions
    AST_BINARY_EXPRESSION,
    AST_UNARY_EXPRESSION,
    // `expr!` — unwrap-or-trap on a (value, err) tuple: yields the first
    // slot, panics if the trailing error slot is non-empty. Single child:
    // the tuple-returning operand.
    AST_TUPLE_UNWRAP,
    AST_FUNCTION_CALL,
    AST_ACTOR_REF,
    AST_IDENTIFIER,
    AST_LITERAL,
    AST_ARRAY_LITERAL,
    AST_TUPLE_LITERAL,          // (a, b, ...) — parenthesized expression list.
                                // Only legal as an argument to an extern
                                // whose parameter is tuple-typed (#1033);
                                // codegen packs it into the synthesized
                                // _tuple_* struct by value.
    AST_ARRAY_ACCESS,
    AST_MEMBER_ACCESS,
    AST_STRUCT_LITERAL,
    AST_STRING_INTERP,      // interpolated string "Hello ${expr}"
    AST_NULL_LITERAL,       // null pointer literal
    AST_PTR_AS_STRUCT_CAST, // `expr as *StructName` — view a raw ptr as
                            // a pointer-to-struct. children[0] = expr
                            // (must be ptr-typed); value = struct name.
                            // Result type is TYPE_PTR with element_type
                            // = TYPE_STRUCT{name}; member-access codegen
                            // emits `->field` not `.field`.
    AST_SLICE_EXPR,         // #1286 `s[lo..hi]` / `s[lo..]` / `s[..hi]` /
                            // `s[..]`. children[0] is the base (a `T[]`
                            // slice or a `T[N]` array); `value` spells which
                            // bounds are present ("lo..hi", "lo..", "..hi",
                            // ".."), and the present bounds follow the base
                            // in that order. node_type is the element's
                            // unsized TYPE_ARRAY: a non-owning slice sharing
                            // the base's storage, no copy, no allocation.
    AST_SLICE_FROM_ARRAY,   // #1286 coercion node the typechecker inserts
                            // where a `T[N]` array (or `null`) flows into a
                            // `T[]` slot: children[0] is the array, `value`
                            // is its length. Lowers to aether_slice_make.
    AST_SLICE_TO_PTR,       // #1286 coercion node inserted where a `T[]`
                            // slice flows into a raw-pointer slot (a `ptr`
                            // parameter, an extern's `T[]` parameter, `free`,
                            // pointer arithmetic, a null comparison):
                            // children[0] is the slice. Lowers to `.ptr`.
    AST_PTR_AS_ARRAY_CAST,  // `expr as T[]` — view a raw ptr as a typed
                            // C array (element_type[]). children[0] = expr
                            // (must be ptr-typed); node_type carries
                            // TYPE_ARRAY with element_type populated and
                            // array_size = -1. Codegen emits
                            // `((T*)(expr))`; AST_ARRAY_ACCESS on the
                            // result then emits `((T*)(expr))[i]` which
                            // C scales by `sizeof(T)`. No bounds check —
                            // matches `as *StructName`'s
                            // trust-the-author posture (the same systems-
                            // programming escape hatch). Used by ports
                            // of C code that need to index a malloc'd
                            // typed buffer without the `mem.get_int(p,
                            // 4*i)` boilerplate.
    AST_PTR_AS_FN_CAST,     // `expr as fn(T1, T2, ...) -> R` — view a
                            // raw ptr as a typed C function pointer.
                            // children[0] = expr (must be ptr-typed);
                            // node_type carries the TYPE_FUNCTION with
                            // signature populated.  Codegen at the
                            // value-use site (call-expression) emits
                            // the matching C function-pointer cast
                            // before invocation.  Storage of the
                            // resulting value stays `void*`; the
                            // signature is only consulted to synthesise
                            // the cast at call sites and to typecheck
                            // arity/types of the call's arguments.
    AST_IF_EXPRESSION,      // if cond { expr } else { expr } — value-producing

    // Compile-time layout builtins over extern/struct types. Both
    // yield an int. `value` holds the struct type name; for OFFSETOF
    // children[0] is an AST_IDENTIFIER naming the field. Codegen emits
    // C's sizeof(T) / offsetof(T, field) so the value always matches
    // the real C struct layout (no hand-maintained offset constants).
    AST_SIZEOF,             // sizeof(TypeName)
    AST_OFFSETOF,           // offsetof(TypeName, fieldName)
    AST_PURITY_QUERY,       // __pure(funcName) — folds to a compile-time bool (#522)

    // heap.new(T) — zero-initialised heap allocation of a POD struct,
    // returning `*T` (issue #564). `value` holds the struct type name;
    // node_type is TYPE_PTR with element_type = TYPE_STRUCT{name}.
    // POD-only: the typechecker rejects any struct with a `string` or
    // other heap-managed field (those need an ownership model first).
    // Codegen emits `((T*)calloc(1, sizeof(T)))`. Freed with the
    // ordinary call `heap.free(p)`, codegen-lowered to `free(p)`.
    AST_HEAP_NEW,           // heap.new(TypeName)

    // C variadic-consumer intrinsics. Let an Aether function declared
    // with a trailing `...` param read its varargs the way C does.
    //   AST_VA_START — `va_start()`; yields an opaque ptr (va_list
    //     cookie). The variadic function's prologue emits the hidden
    //     `va_list` decl + `va_start(..., <last named param>)`; this
    //     node just yields its address. No children.
    //   AST_VA_ARG   — `va_arg(vap, TYPE)`; children[0] = the cookie
    //     expr; node_type = the requested type. Emits
    //     `va_arg(*(va_list*)vap, <ctype>)`.
    //   AST_VA_END   — `va_end(vap)`; children[0] = the cookie expr.
    //     Emits `va_end(*(va_list*)vap)`. Yields void.
    AST_VA_START,
    AST_VA_ARG,
    AST_VA_END,

    // Closures
    AST_CLOSURE,            // |params| -> expr  OR  |params| { block }
    AST_CLOSURE_PARAM,      // parameter in a closure: name [: type]

    // Named arguments
    AST_NAMED_ARG,          // name: expr in function call arguments

    // Types
    AST_TYPE_ANNOTATION,
    AST_ACTOR_REF_TYPE,
    AST_ARRAY_TYPE,
    
    // Special
    AST_PRINT_STATEMENT,

    // #480 distinct types. Appended at the END of the enum on purpose:
    // inserting mid-enum shifts later values and (with incremental builds)
    // leaves stale .o compiled against the old numbering.
    AST_DISTINCT_TYPE_DEF,  // `type Name = distinct Base` — `value` is Name,
                            // `node_type` is the base Type. Zero-cost: emits no
                            // C; the typechecker registers Name as a nominally
                            // distinct type over Base.
    AST_VALUE_CAST,         // `expr as T` for a scalar / distinct target — a
                            // zero-cost nominal (un)wrap or numeric conversion.
                            // children[0] = operand; node_type = target type.
    // #340 Optionals. Appended at END so existing enum values keep their
    // numbering (a mid-enum insert + incremental build leaves stale .o).
    AST_NONE_LITERAL,       // `none` — the empty optional. node_type is the
                            // concrete `T?` inferred from context.
                            // Force-unwrap `x!` reuses AST_TUPLE_UNWRAP, which
                            // is polymorphic on the operand: an optional `T?`
                            // yields T (panics on none), a `(value, err)` tuple
                            // yields the first slot.
    AST_NULL_COALESCE,      // `x ?? d` — yields T (x's value) or d if none.
                            // children[0] = optional, children[1] = default.
    AST_OPTIONAL_CHAIN,     // `x?.field` — none-propagating field access,
                            // yields `fieldT?`. value = field; children[0] = x.
    // #914 sum/variant types. `type Name = A | B | C` — a tagged union over
    // existing struct variants. value = the sum type name; each child is an
    // AST_IDENTIFIER naming a variant struct.
    AST_SUM_TYPE_DEF,
    // #913 error handler `expr or { … }` / `expr or default`. children[0] =
    // the fallible (value, err) expression; children[1] = the handler (a
    // block that yields a value or exits, or a bare default expression). `err`
    // is bound inside a block handler.
    AST_OR_ELSE,
    // #1047 match/switch case-label selectors. Appended at END to keep node
    // numbering stable (incremental builds need `make clean` after this edit).
    AST_MATCH_RANGE,        // `lo..=hi` / `lo..<hi` in a case label. children[0]
                            // = lo, children[1] = hi. `annotation` is
                            // "inclusive" (..=) or "halfopen" (..<).
    AST_MATCH_ALT,          // comma-listed alternatives in one case label
                            // (`1, 2, 5..=9`). Each child is a selector: a
                            // literal expression or an AST_MATCH_RANGE.
    // #1044 first-class enums. Appended at END to keep node numbering stable
    // (incremental builds need `make clean` after this edit).
    AST_ENUM_DEFINITION,    // `enum Name { A, B = 5, C }`. `value` = enum name;
                            // children are AST_ENUM_MEMBER nodes in source order.
    AST_ENUM_MEMBER,        // one member. `value` = member name; children[0] (if
                            // present) is the explicit value expression, else the
                            // value is previous + 1 (first defaults to 0).
    // #1046 bit_set. Appended at END to keep node numbering stable (incremental
    // builds need `make clean` after this edit).
    AST_BITSET_LITERAL,     // `bit_set[E]{ E.A, E.B }`. `node_type` is the
                            // TYPE_BITSET; children are the member expressions
                            // (each an AST_MEMBER_ACCESS `E.Member`, normalized
                            // from bare `Member` at parse time). Empty braces
                            // (`bit_set[E]{}`) yield the empty set (0 children).
    AST_BITSET_CARD,        // `card(s)`, the cardinality (popcount) of a
                            // bit_set. children[0] is the bit_set expression;
                            // lowers to `__builtin_popcountll`. Result is int.
    // #1132 bitstruct. Appended at END to keep node numbering stable (incremental
    // builds need `make clean` after this edit).
    AST_BITSTRUCT_DEFINITION, // `bitstruct Name : uint8_t { f: bool 0, g: int 1..=3 }`
                            // `value` = the bitstruct name; `node_type` is the
                            // backing integer Type (an unsigned C ABI alias).
                            // Children are AST_BITSTRUCT_FIELD nodes in source
                            // order. Unlike an extern-struct bitfield, this never
                            // emits a C bitfield: it lowers to shift/mask on the
                            // backing integer, so the layout is exact and
                            // endianness-independent.
    AST_BITSTRUCT_FIELD,    // one field. `value` = field name; `node_type` = the
                            // field's declared type (bool, or an integer type).
                            // `bit_lo` / `bit_hi` are the INCLUSIVE bit range
                            // (a single-bit field has bit_lo == bit_hi). NB the
                            // shared `bit_width` slot is deliberately NOT reused
                            // here — it already means two different things
                            // (extern-struct bit width, and @c_struct byte
                            // offset), and a third meaning would be a trap.

    // #error-unification P3: `fault NotFound, PermissionDenied, ...` — a set of
    // named error identities. `value` is unused; children are AST_IDENTIFIER
    // nodes, one per member name (in source order). Each member lowers to an
    // interned string constant whose CONTENT is its namespace-qualified name
    // (`"fs.NotFound"`), so a fault value IS a `const char*` string: it prints
    // as its name, satisfies the `e && e[0]` presence convention, and
    // `err == fs.NotFound` compares by content (string `==` is already a
    // strcmp). The qualified name is filled in at module-merge time when the
    // namespace prefix is known (bare name in the main module).
    AST_FAULT_DEFINITION,
    // #1259: top-level `@link("-lfoo -lbar")` in a module declares the
    // native libraries that module needs. Codegen unions these across the
    // resolved import closure into the `// aether-link:` header comment,
    // replacing hardcoded per-module rows in g_link_reqs. Appended at the
    // enum END: inserting mid-enum invalidates every compiled .o (see
    // the enum-insert note in the repo docs).
    AST_LINK_DIRECTIVE,
    // #2125: top-level `@source("lanes.c")` in a module names a C file the
    // module ships, relative to the module's own directory. Codegen resolves
    // it and lists it in the `// aether-source:` header lines that follow
    // `// aether-link:`; `ae` compiles those files into the build whenever
    // the module is in the import closure. Appended at the enum END too.
    AST_SOURCE_DIRECTIVE,
    // #1986: top-level `@c_include("header.h")` in a module — the header
    // the generated C must include for this module's externs to resolve to
    // the definitions that header carries. A `static inline` accessor is
    // the reason: declared out of line it is a call the C compiler cannot
    // see through, and a hot loop over a packed buffer pays for that;
    // included, it is the load it names and the loop vectorises.
    AST_C_INCLUDE_DIRECTIVE,
    // #2200: `cfn Name(a: T1, b: T2) -> R` — a NAMED C function-pointer
    // type. `value` is Name; `node_type` is the TYPE_FUNCTION (is_fnptr=1)
    // signature. It is the typedef form of `fn(T1, T2) -> R`: an annotation
    // `x: Name` or a cast `p as Name` resolves (resolve_cfn_types) to that
    // signature, so a GetProcAddress'd OpenGL/Vulkan entry point is declared
    // once and called with C's calling convention everywhere. Emits no C of
    // its own: storage stays `void*` and each call site carries the typed
    // cast, exactly as the anonymous spelling does. Appended at the enum END.
    AST_CFN_TYPE_DEF,
    // #2298 `@derive(schema)`. AST_FIELD_ATTRIBUTE is one `@name(args)`
    // written after a struct field's type: `value` is the name, each child an
    // AST_LITERAL argument whose node_type is TYPE_INT, TYPE_FLOAT,
    // TYPE_STRING or TYPE_BOOL (a leading `-` is folded into the literal's
    // text). They are the only children an AST_STRUCT_FIELD has; the
    // schema table carries them. AST_SCHEMA_OF is never parsed: the derive
    // pass synthesizes `T_schema() -> ptr { return <AST_SCHEMA_OF T> }`, and
    // codegen lowers it to the address of T's static table. `value` is T.
    AST_FIELD_ATTRIBUTE,
    AST_SCHEMA_OF,
    // `f(args) quote |a: T| { body }` (docs/quote.md): a trailing block the
    // call receives as a tree (a std.quote Tree) instead of a closure.
    // Children are AST_CLOSURE_PARAM nodes, then the AST_BLOCK body, as an
    // AST_CLOSURE's are. The type checker checks the body, lowers it to the
    // tree it stands for (analysis/quote.c), and takes the body off the
    // node, so no later pass sees the quoted statements as code to run;
    // `value` is then the quote's index in that table. Not an AST_CLOSURE
    // with a marker: codegen special-cases closures in many places, and
    // closure discovery would hoist it.
    AST_QUOTE,
    // `protocol Name { from -> Message -> to ... }` (#385): the messages an
    // actor reference may be sent, and in which order. `value` is the
    // name; children are AST_PROTOCOL_TRANSITION nodes in source order, the
    // first naming the initial state.
    AST_PROTOCOL_DEFINITION,
    // One `from -> Message -> to` line of a protocol: `value` is the
    // message; children are two AST_IDENTIFIER nodes, the state it is sent
    // in and the state it leads to.
    AST_PROTOCOL_TRANSITION,
    // Top-level `@pkg_config("gtk4 epoxy")` in a module: packages whose
    // pkg-config --cflags and --libs the build takes whenever the module is
    // in the import closure. `value` is the package list as written;
    // `annotation` is NULL for a required list, or "optional" and/or
    // "define=NAME" (`@pkg_config("libnotify", optional, define: "NAME")`).
    // Codegen writes the `// aether-pkg-config:` header lines; ae runs
    // pkg-config. Appended at the enum END, as the directives above.
    AST_PKG_CONFIG_DIRECTIVE,
    // Top-level `@cflags("-fobjc-arc")` in a module: flags the C compile of
    // the program takes whenever the module is in the closure, as the
    // `// aether-cflags:` header line. Inside a `when target.os == ...` arm
    // they are the flags of that target only.
    AST_CFLAGS_DIRECTIVE,
    // `return E from f`: E is the result of the innermost active call of f,
    // a function of the same module, and the functions in between are left.
    // children = the values of E; `value` names f; node_type is f's result
    // once checked. No AST_RETURN_STATEMENT: what it gives is no result of
    // the function it is written in, which every walk over a function's
    // returns would take it for. (analysis/return_from.c)
    AST_RETURN_FROM
} ASTNodeType;

typedef enum {
    TYPE_INT,
    TYPE_INT64,
    TYPE_UINT64,
    TYPE_UINT32,        // unsigned 32-bit — underlying kind for the
    TYPE_UINT16,        // uint32_t / uint16_t / uint8_t C ABI aliases.
    TYPE_UINT8,         // No bare keyword; reached only via c_abi_alias.
    TYPE_DURATION,      // signed 64-bit nanosecond count
    TYPE_FLOAT,
    TYPE_LONGDOUBLE,    // C `long double` — widest numeric (#749). Reached
                        // via the `longdouble` type name; no source literal.
    TYPE_FLOAT32,       // C `float` — 32-bit (#1033). Spelled `f32`; exists
                        // for extern tuple params/returns whose C struct
                        // fields are float (raylib Vector2 et al). Aether
                        // arithmetic still promotes to double.
    TYPE_BOOL,
    TYPE_BYTE,          // unsigned 8-bit (`unsigned char` in C). Type-precision
                        // for struct fields, function params, returns, locals.
                        // For bulk byte storage, use std.bytes (the mutable
                        // buffer) — `byte` is the single-octet primitive only.
    TYPE_STRING,
    TYPE_ACTOR_REF,
    TYPE_MESSAGE,
    TYPE_ARRAY,
    TYPE_STRUCT,
    TYPE_VOID,
    TYPE_PTR,           // void* for C interop
    TYPE_WILDCARD,
    TYPE_TUPLE,         // (T1, T2, ...) for multiple return values
    TYPE_FUNCTION,      // |param_types| -> return_type (closures)
    TYPE_UNKNOWN,
    TYPE_OPTIONAL,      // #340 `T?` — element_type is the wrapped type T.
                        // Lowers to a per-T tagged struct `ae_opt_<T>`
                        // `{ bool has; T val; }`. Appended at END to keep the
                        // existing kind numbering stable.
    TYPE_SUM,           // #914 sum/variant type. `struct_name` is the sum's
                        // name; `tuple_types[0..tuple_count)` are the variant
                        // Types (each TYPE_STRUCT). Lowers to a tagged union
                        // `{ <Name>_tag tag; union { ... } data; }`.
    TYPE_ISOLATED,      // #479 `Isolated[T]`, a compile-time-only, move-only
                        // (linear) wrapper for actor message payloads.
                        // element_type is the wrapped T. Nominal (an Isolated
                        // is never assignable to a bare T or vice versa);
                        // lowers to T's C type with zero runtime cost. Appended
                        // at END to keep kind numbering stable (incremental
                        // builds need `make clean` after this edit).
    TYPE_ENUM,          // #1044 first-class enum. `struct_name` = enum name.
                        // A named set of integer constants; lowers to a C
                        // `typedef enum { Name_Member = v, ... } Name;` with
                        // zero runtime cost. Nominal (compares equal only to the
                        // same-named enum; interconverts with int only via the
                        // rules in is_type_compatible). Appended at END.
    TYPE_BITSET,        // #1046 `bit_set[E]`, a set of enum members backed by an
                        // unsigned 64-bit word. element_type is the member enum
                        // (a TYPE_ENUM). Each member occupies the bit at its enum
                        // value (members must lie in 0..63). Nominal: a bit_set is
                        // never an int, and two bit_sets match only when their
                        // element enums match. Lowers to `unsigned long long` with
                        // zero runtime cost; set ops become bitwise ops. Appended
                        // at END to keep kind numbering stable (incremental builds
                        // need `make clean` after this edit).
    TYPE_BITSTRUCT,     // #1132 `bitstruct Name : uint8_t { ... }`. `struct_name` =
                        // the bitstruct name; `element_type` = the backing integer
                        // type (always an unsigned fixed-width alias). Nominal: a
                        // bitstruct is never implicitly an int, and two bitstructs
                        // match only when their names match — crossing the boundary
                        // needs an explicit `as`. Lowers to the backing integer with
                        // zero runtime cost; field reads/writes become shift/mask,
                        // never a C bitfield (whose signedness and layout are
                        // implementation-defined). Appended at END to keep kind
                        // numbering stable (incremental builds need `make clean`).
    /* #2146: fixed-width vector lanes, lowered to the GCC/Clang vector
     * extensions (`__attribute__((vector_size(16)))`) — four f32 lanes, two
     * float (double) lanes, and the integer vector a lane comparison yields,
     * which is the mask `lanes.select` takes. Appended at the enum END for
     * the same reason as the two above. */
    TYPE_F32X4,
    TYPE_F64X2,
    TYPE_I32X4,
    TYPE_I64X2,         /* the mask an f64x2 comparison yields (2 x 64-bit) */
    TYPE_I16X8,         /* eight 16-bit integer lanes (#2212, integer kernels) */
    TYPE_F32X8,         /* eight f32 lanes, one AVX register (#2428) */
    TYPE_I32X8,         /* the mask an f32x8 comparison yields (8 x 32-bit) */
    TYPE_F64X4,         /* four double lanes, one AVX register (#4081) */
    TYPE_I64X4          /* the mask an f64x4 comparison yields (4 x 64-bit) */
} TypeKind;

typedef struct Type {
    TypeKind kind;
    struct Type* element_type; // For arrays and actor refs
    int array_size; // For fixed-size arrays
    char* struct_name; // For struct types
    // C ABI scalar alias (size_t, uint32_t, intptr_t, time_t, ...).
    // When non-NULL, codegen emits this exact C spelling instead of
    // the `kind`'s default. `kind` still governs all typechecking,
    // arithmetic, and promotion — the alias is purely the emitted
    // spelling, so a C extern prototype matches the system header.
    // NULL for every non-alias type. See redis-porting-language-gaps.md
    // "P0: C ABI Scalar Aliases".
    char* c_alias;
    // #480 distinct types: when non-NULL, this is a nominally-distinct type
    // named `distinct_name` whose machine representation is `kind` (zero cost —
    // codegen emits the base C type). Two types with different distinct names,
    // or a distinct type vs its base, are NOT compatible without an explicit
    // `as` cast, even when `kind` matches. NULL for every non-distinct type.
    char* distinct_name;
    // #1044 enum-indexed array `[E]T`: when non-NULL on a TYPE_ARRAY, the array
    // has one slot per member of enum `index_enum_name` and is indexed by an
    // `E` value (`labels[Dir.North]`), not a raw int. `element_type` is the
    // element T; `array_size` is the slot count (max member value + 1). NULL for
    // an ordinary integer-indexed array. Zero runtime cost (a plain C array).
    char* index_enum_name;
    // Tuple support (multiple return values)
    struct Type** tuple_types;  // Array of element types (NULL if not tuple)
    int tuple_count;            // Number of tuple elements (0 if not tuple)
    // Per-element heap-ownership tags for the tuple-destructure
    // heap-tracker emit (issue #420). Parallel array, length ==
    // tuple_count. Element value: 1 = the source-position is a
    // fresh heap allocation the destructured LHS now owns
    // (caller must `free` to avoid leak); 0 = borrow / non-heap /
    // unknown. Default 0 so unannotated tuple-returning externs
    // preserve the pre-#420 silent behaviour. Populated by the
    // parser's `@heap` / `@borrow` annotation handler at the
    // tuple-element position; consumed by the
    // `AST_TUPLE_DESTRUCTURE` codegen path. NULL when tuple_count
    // is 0 OR no annotation was supplied.
    int* tuple_heap_flags;
    // Function/closure type support
    struct Type** param_types;  // Parameter types (NULL if not function type)
    int param_count;            // Number of parameters (0 if not function type)
    // #2980: per parameter, what a function of this type does with a `ptr`
    // it is given (FnParamMode: borrowed, `@into`, `@keep`). Parallel to
    // param_types; NULL when every parameter borrows. Only a closure's type
    // (is_fnptr 0) carries modes: a typed C function pointer's borrow.
    int* param_modes;
    struct Type* return_type;   // Return type (NULL if not function type)
    // 1 = this TYPE_FUNCTION represents a raw C function pointer
    // (storage = void*, call site emits typed cast).  Default 0 =
    // an _AeClosure-shaped Aether closure value (storage = _AeClosure
    // struct with .fn + .env, call site emits closure dispatch).
    // Set on cast results from `expr as fn(T1, T2, ...) -> R` and on
    // any local/param annotated with `: fn(T1, T2, ...) -> R`.
    int is_fnptr;
    // For anonymous compound types produced by `extern struct` union /
    // nested-struct fields (issue #4 — extern struct unions). Points at
    // the originating AST_STRUCT_FIELD_UNION or AST_STRUCT_FIELD_NESTED
    // node so the typechecker can resolve `expr.u.f64` by walking the
    // compound's children directly — they have no global struct name to
    // look up. NULL on all other types. Borrowed pointer (the AST owns
    // the storage), so don't free on type teardown.
    struct ASTNode* compound_node;
    // #2460: on a closure's erased TYPE_FUNCTION, the closure literal the
    // value is known to be (set by the type checker, carried by clone_type to
    // the binding, an alias of it and a call that returns it), so `call(f,
    // ...)` takes its result type from the literal's body. The type stays
    // erased for compatibility; this only informs the call. Borrowed like
    // compound_node; NULL everywhere else.
    struct ASTNode* closure_literal;
    // #913: a fallible result type `T!`. Represented as the existing
    // `(T, string)` (value, err) TUPLE so it is ABI-interchangeable with the
    // stdlib convention; this flag marks it as a result so `expr!` PROPAGATES
    // (rather than panics) inside a `T!`-returning function and so an `or {}`
    // handler / the "must handle" check apply. 0 on a plain tuple.
    int is_result;
    // On a struct type spelled with its module, `mod.T` or `*mod.T`: the
    // module path as written (`mod`, `a.b`), interned. Struct types are
    // module-scoped: the merge resolves `mod.T` to that module's struct
    // (renaming `struct_name` to its merged `<ns>_T`), and
    // check_qualified_types holds the qualifier to a module that defines and
    // exports the type. NULL on a bare name.
    const char* qualifier;
} Type;

/* realloc that cannot fail. The `p = realloc(p, n)` idiom used across
 * the compiler both loses the original pointer when realloc returns
 * NULL and leaves the next statement dereferencing NULL. A compiler
 * cannot meaningfully continue past OOM, so this reports and exits
 * rather than corrupting the caller. */
void* aether_xrealloc(void* ptr, size_t size);

/* The compiler's intern table (#2539): a name or spelling of any length,
 * one copy per distinct text, valid for the rest of the process. Out of
 * memory ends the compile, as aether_xrealloc does. */
const char* aether_intern(const char* s);
const char* aether_intern_n(const char* s, size_t n);
const char* aether_internv(const char* fmt, va_list ap);
const char* aether_internf(const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* What ASTNode.default_arg says. */
enum { DEFAULT_ARG_FILLED = 1, DEFAULT_ARG_CHECKED = 2, DEFAULT_ARG_REFUSED = 3 };

typedef struct ASTNode {
    ASTNodeType type;
    char* value;                // For literals, identifiers, etc.
    Type* node_type;           // Type information for this node
    struct ASTNode** children;  // Array of child nodes
    int child_count;
    int line;
    int column;
    int slot_escapes;          // #4267: 1 on a name a tuple destructure binds
                               // inside an if, switch, match or while that is
                               // read after that statement, where nothing else
                               // declares it (hoist_mark_tuple_slots). Check
                               // state: the artifact codec refuses it. In the
                               // padding before annotation: ASTNode keeps its
                               // size.
    char* annotation;          // Optional metadata (e.g., defer factory name)
    int is_imported;           // 1 if cloned in from another module by
                               // module_merge_into_program; codegen emits
                               // such functions as `static` so each TU gets
                               // a private copy and the linker doesn't see
                               // them as duplicate symbols.
    int bit_width;             // For AST_STRUCT_FIELD nodes: bit-width
                               // annotation `name: type : NN`. 0 = plain
                               // field (no bitfield). >0 = emitted as
                               // `type name : NN;` so the C compiler
                               // handles bit-extract on access. Bitfields
                               // are only meaningful on extern structs
                               // (AST_STRUCT_DEFINITION with extern flag
                               // — see annotation slot below).
                               // ALSO overloaded as the byte offset on the
                               // AST_STRUCT_FIELD children of an AST_C_STRUCT_DEF
                               // (#891). Do NOT give it a third meaning; #1132's
                               // bitstruct fields use bit_lo/bit_hi below.
    int bit_lo;                // AST_BITSTRUCT_FIELD (#1132): the INCLUSIVE low and
    int bit_hi;                // high bit indices of the field within its
                               // bitstruct's backing integer. A single-bit field
                               // (`f: bool 3`) has bit_lo == bit_hi == 3. The
                               // source may spell the range either inclusively
                               // (`1..=3`) or exclusively (`1..<4`); the parser
                               // normalises both to the inclusive pair here, so
                               // codegen never has to know which was written.
                               // Width is (bit_hi - bit_lo + 1).
    char* source_file;         // Originating .ae path (set by ast_stamp_source_file
                               // after parse). Codegen uses this to emit `#line N
                               // "path"` directives so gcc/gdb/gcov see .ae line
                               // numbers, not the merged-.c position. NULL for
                               // synthetic nodes the parser/typechecker invent
                               // out of thin air; codegen falls back to the last
                               // known file in that case.
    int type_inferred;         // AST_VARIABLE_DECLARATION: 1 when the
                               // declaration had NO explicit type annotation
                               // (Python-style `x = expr`), so its type is
                               // inferred from the initializer. Survives the
                               // pre-typecheck inference that fills node_type,
                               // unlike a TYPE_UNKNOWN sentinel. Drives the
                               // #698 silent-narrowing guard.
                               // Also set on a function PARAMETER whose type
                               // was supplied by call-site propagation rather
                               // than written down, which is the same
                               // distinction: only an inferred parameter may
                               // be widened by a later call site (#1972).
                               // And on a FUNCTION DEFINITION (or builder)
                               // written with no result type: its result is
                               // what inference finds in its `return`s, so it
                               // claims one only where it returns a value
                               // (#2684).
    int end_line;              // AST_BLOCK parsed from source: the line and
    int end_column;            // column of its closing `}`, where control
                               // leaves the block by falling off its end
                               // (#2684). 0 on a block the compiler made.

    /* Allocated slots in `children`. Only add_child maintains this;
     * code that replaces the array wholesale resets it to 0, which
     * merely forces the next add_child to regrow. The invariant that
     * matters is capacity <= slots actually allocated. */
    int child_capacity;

    /* Set once a per-node analysis warning has been emitted for this node, so
     * a lint living in `infer_type` (which runs whenever a node's type is
     * queried, i.e. more than once) reports at most once. Zero-initialized by
     * create_ast_node. */
    int warned;

    /* #3849: on a function definition written `@inline`, 1. A flag of its
     * own, not an `annotation` marker, so it stacks with what a function
     * carries there (an effect tag, @c_callback, @quotable). Codegen emits
     * the function always-inline (fn_is_forced_inline); the checker refuses
     * what C cannot inline (check_inline_functions). Parse state, so the
     * artifact codec carries it. */
    int is_inline;

    /* #2292: on a constant codegen renamed, the name it was declared with;
     * NULL otherwise. The symbol catalog and export lists speak the source
     * language, so they read this rather than the emitted C name. */
    char* source_name;

    /* #2520: a string literal (AST_LITERAL or AST_PATTERN_LITERAL typed
     * string) that holds a NUL carries its byte count here, and `value` is
     * value_len bytes plus a terminator; codegen emits such a literal as a
     * static, length-carrying AetherString. 0 on every other node: `value`
     * is a C string. ast_literal_length reads either. */
    int value_len;

    /* #3892: on a module's constant the generated C never names, kept in the
     * program, 1: codegen defines no static for it, which nothing would
     * reference (-Wunused-const-variable under -Wall). A package library's
     * constant nothing uses, which its catalog records as text, and one only
     * file-scope initializers name, which codegen writes as its value
     * (ast_const_written_as_value) and reads from the declaration. Set by
     * the sweep after type checking (module_sweep_unreachable), so the
     * artifact codec does not carry it and refuses an AST that has it. In
     * the padding before origin_module: ASTNode keeps its size. */
    int no_static;

    /* #2614: on a function, builder, actor, constant or `@extern` cloned in
     * by module_merge_into_program, the registered name of the module it was
     * written in; NULL on the program's own code. A qualified `ns.name` in
     * such a body resolves against that module's imports, not the program's,
     * so a module that calls another module it never imported is rejected
     * in every program, exactly as `ae check` of the module rejects it. It
     * is also what tells the program's own definitions, which shadow a glob
     * import, from merged ones (#2632). */
    char* origin_module;

    /* #2850: on a call whose named arguments the checker put in parameter
     * order, the order they are evaluated in, which is the order written:
     * arg_order[k] is the index among `children` of the k-th argument the
     * source gives (the defaults it leaves out after them, in parameter
     * order). arg_order_count is child_count when it was set; NULL and 0
     * on every other node. */
    int* arg_order;
    int arg_order_count;

    /* #4083: on a default argument the checker cloned into a call, 1. Its
     * names resolve where the function was declared: in the scope of the
     * file it was written in (origin_module, NULL for the program's own
     * file), as that function's body resolves them, never in the caller's.
     * The caller's locals are not the function's, and the modules it
     * imports are not the caller's. Evaluated at the call site all the
     * same. On the default a parameter declares, whether it has been
     * checked (DEFAULT_ARG_CHECKED) and refused (DEFAULT_ARG_REFUSED).
     * Check state, not parse state: the artifact codec never sees it. */
    int default_arg;

    /* #3086: on a call the checker typed against an extern, that extern's
     * declaration: a module's own extern is not merged into the program,
     * so this is how what the call keeps is read from its declaration. Not
     * owned; NULL on every other node. */
    struct ASTNode* callee_extern;
} ASTNode;

// Type functions
Type* create_type(TypeKind kind);
Type* create_array_type(Type* element_type, int size);
/* #1286: is `t` a slice — an unsized `T[]` (array_size <= 0) that is not an
 * enum-indexed `[E]T` (whose size is filled in by the typechecker)? */
int type_is_slice(const Type* t);
/* #1286: is `t` a fixed-size `T[N]` array (array_size > 0, or `[E]T`)? */
int type_is_sized_array(const Type* t);
Type* create_optional_type(Type* inner);   // #340 `T?`
Type* create_actor_ref_type(Type* actor_type);
Type* create_tuple_type(int count, ...);  // create_tuple_type(2, type_a, type_b)
Type* create_sum_type(const char* name);  // #914 `type Name = A | B | C`
Type* create_bitset_type(Type* element_enum);  // #1046 `bit_set[E]`
Type* create_bitstruct_type(const char* name, Type* backing);  // #1132 `bitstruct`
Type* create_result_type(Type* inner);    // #913 fallible `T!` -> (T, string)
Type* create_function_type(int param_count, Type** param_types, Type* return_type);

/* #2980: what a function does with a `ptr` parameter, as its type says.
 * Ordered: each lets the callee do more and asks more of the caller, so a
 * function may stand for a type whose mode at each parameter is its own or
 * one to its right, never to its left. */
typedef enum { FN_MODE_BORROWED = 0, FN_MODE_INTO = 1, FN_MODE_KEEP = 2 } FnParamMode;
/* The mode of parameter `i` of function type `t` (borrowed when none). */
int fn_type_param_mode(const Type* t, int i);
/* Set it, allocating the modes on the first non-borrowed one. */
void fn_type_set_param_mode(Type* t, int i, int mode);
/* Does any parameter of `t` keep or pass on what it is given? */
int fn_type_has_modes(const Type* t);
/* The type a value that is either `a` or `b`, two function values, is
 * called through (#2980 review): at each parameter the stronger mode
 * (borrowed < @into < @keep), where either function may stand. A fresh Type,
 * or NULL unless both are closure values of one shape (modes aside) with a
 * mode between them, or one is an erased `fn` beside a moded type. */
Type* fn_type_mode_join(const Type* a, const Type* b);
void free_type(Type* type);
const char* type_to_string(Type* type);
/* #2832: `type` as the source spells it, for a diagnostic: a distinct type
 * and a struct by their names, an erased closure as `fn` and any other
 * function type as `fn(P) -> R`, `T?`, `(A, B)`, `T[N]`, `*T`. Interned.
 * type_to_string spells a closure by its signature (`|| -> void`) and a
 * distinct type by its representation, as the --emit=lib catalog and the
 * schema tables use it; a message names the type the program wrote. */
const char* type_spelled(Type* type);
/* Module-scoped struct types: the merged name `<ns>_<Name>` of a module's
 * struct, mapped back to the name it was written with (`Name`) and to its
 * module-qualified spelling (`ns.Name`). Any other name maps to itself.
 * Registered by the module merge; reset at the start of each merge. */
void ast_struct_names_reset(void);
void ast_struct_name_register(const char* cname, const char* source, const char* display);
const char* ast_struct_source_name(const char* cname);
const char* ast_struct_display_name(const char* cname);

/* Node kinds that carry a name without binding one: a reference, a call, a
 * field, an operator, a literal's text. Every other kind carrying a name is
 * taken to bind it: a parameter, a local, a pattern or closure parameter,
 * actor state, a catch or loop variable, and any kind not listed here. */
int ast_names_without_binding(const ASTNode* n);

/* Does anything in `n`'s subtree bind `name` (ast_names_without_binding)? A
 * program-level constant of that name is not what the subtree's references
 * to it read, as codegen decides when it renames constants. */
int ast_binds_name(const ASTNode* n, const char* name);
/* Remove every `hide` / `seal except` directive from `n`'s subtree: once the
 * program has type-checked they have no say in the code generated. */
void ast_drop_scope_directives(ASTNode* n);
/* #2297: `type` as Aether source that parse_type reads back to the same
 * type. Returns 0 (and an empty buf) when it has no faithful spelling. */
int type_to_aether_source(const Type* type, char* buf, size_t cap);
int type_to_aether_source_base(const Type* type, char* buf, size_t cap);
int type_to_aether_source_named(const Type* type, char* buf, size_t cap,
                                const char* (*name_of)(const Type* t, void* ctx), void* ctx);
int types_equal(Type* a, Type* b);
/* The wider of two numeric types, as a fresh Type, or NULL when either is
 * not numeric: float kinds over integers, 64-bit over 32-bit, uint32 over
 * int (C's usual arithmetic conversions). Equal rank keeps `a`. The one
 * join rule for an array literal's elements, a local bound in several
 * branches, and the early inference pass's view of such a local. */
Type* numeric_join_type(Type* a, Type* b);
/* #2854: the type of a value that branches, from two arms (`a` is the type
 * the arm `a_arm` yields, `b` the one `b_arm` does): an if-expression's then
 * and else, a value match's arms in turn. The one join rule for every kind:
 * - numbers join (numeric_join_type), as C's `?:` computes the type of the
 *   two, so a `long` arm is not narrowed into an `int` one; a float literal
 *   beside an `f32` arm takes the f32, as beside an f32 operand (#2151);
 *   but two integers join to a type that holds both (#3064): a signed one
 *   beside an unsigned one is the smallest signed kind wider than it (a
 *   long for an int and a uint32), a signed one beside a uint64 joins with
 *   nothing, and a literal that fits a uint32 or a uint64 beside it takes
 *   that type;
 * - equal types are that type: a struct, a string, a fixed-size array of one
 *   element type and length (#3004);
 * - an optional beside a value its element joins with, or beside `none`, is
 *   the optional (#2983);
 * - a sum beside one of its variants, and two variants of one sum, are the
 *   sum (#2983, #2996); each arm is then wrapped into it;
 * - tuples of one length join position by position (#3003).
 * A fresh Type, or NULL when the two do not join: the caller refuses the
 * value or types it by its own rule. */
Type* branch_join_type(Type* a, const ASTNode* a_arm, Type* b, const ASTNode* b_arm);
/* #3064: the arm a join of several values (a value match's arms, a clause
 * set's clauses) is read by after the value `next` joins it, `kept` the arm
 * it was read by before: none once a value that is no literal joins, and
 * while every later value is a literal the one of them that a type must
 * hold most (a negative integer over a non-negative one, else the larger),
 * since the join holds each. On the first literal alone, `0`, `-1` and a
 * uint32 joined to a uint32, and -1 came back as 4294967295. */
const ASTNode* join_arm_after(const ASTNode* kept, const ASTNode* next);
/* #3070: does the written number type `w` hold `v`, a value of type `t`? An
 * integer literal (`7`, `-1`) is held when it is in w's range; any other
 * value when it joins w to w (branch_join_type): an int in a long, a uint32
 * in a uint64, not a signed value in a uint64, a long in an int, or a float
 * in an int. */
int ast_number_holds(Type* w, Type* t, const ASTNode* v);
/* #2996: the program's sum types, for branch_join_type: registered by the
 * checker as it resolves them, reset before each program. */
void ast_sums_reset(void);
void ast_sum_register(const Type* sum);
Type* clone_type(Type* type);

/* True when `t` is a typed pointer to the cons-cell `StringSeq`
 * runtime struct (see std/collections/aether_stringseq.h) — i.e.
 * Aether-side `*StringSeq`. Used by typechecker + codegen to
 * dispatch on cons-cell-typed match expressions, literal targets,
 * and field types. Centralised here so the struct-name literal
 * lives in exactly one place. */
int is_string_seq_ptr_type(const Type* t);

/* Build a fresh `*StringSeq` Type. Caller owns and must `free_type`
 * it. */
Type* make_string_seq_ptr_type(void);

// AST Node functions
ASTNode* create_ast_node(ASTNodeType type, const char* value, int line, int column);
/* #2520: give a string literal node `len` bytes as its value, which may
 * include a NUL; replaces any value it had. */
void ast_set_literal_bytes(ASTNode* node, const char* bytes, int len);
/* #2520: the byte count of a string literal's value, NULs included. */
static inline int ast_literal_length(const ASTNode* node) {
    if (node->value_len > 0) return node->value_len;
    return node->value ? (int)strlen(node->value) : 0;
}
void add_child(ASTNode* parent, ASTNode* child);
void free_ast_node(ASTNode* node);
ASTNode* clone_ast_node(ASTNode* node);
int ast_is_message_value_struct(const ASTNode* n);   /* #4018 */
void print_ast(ASTNode* node, int indent);
const char* ast_node_type_to_string(ASTNodeType type);

// Recursively stamp `source_file` on every node in the subtree that
// doesn't already have one. Idempotent — nodes cloned from imported
// modules already carry their original file, so re-stamping the merged
// program leaves them alone. Called once per file right after
// parse_program returns. Codegen reads node->source_file to emit
// `#line N "path"` directives so gcc/gdb/gcov see .ae line numbers.
void ast_stamp_source_file(ASTNode* node, const char* path);

/* #2729: the name a caller writes for the definition `def`. A function merged
 * in from a module is named `<ns>_<name>` in the program and called
 * `<ns>.<name>`; that spelling is written to `buf` (`cap` bytes) and
 * returned. Any other definition's own name is returned as it is.
 * Diagnostics speak the source language, so they name a definition through
 * this, never through its merged C name. */
const char* ast_source_name(const ASTNode* def, char* buf, size_t cap);
/* #4274: the name the program's own function, builder or `@extern` `def` was
 * written with, where the compiler has given it another in the tree
 * (module_name_own_builtins, a rename off a C library name): what the program
 * publishes it as. Any other definition's name is its `value`. */
const char* ast_written_name(const ASTNode* def);
/* #2799, #3892: is the file-scope constant `cd` one whose C is `static const T
 * name = (value)`, a scalar or a string (not an array, an optional, a
 * struct, a module `var`, a function or a C header's constant)? A file-scope
 * initializer that names such a constant is written with its value, so
 * nothing there names its static. */
int ast_const_written_as_value(const ASTNode* cd);

/* A call's trailing block, `f(x) { ... }`: an AST_CLOSURE valued "trailing".
 * It is no function value: it runs inline, once, where it is written (the
 * checker refuses one where the callee takes an `fn`), so a `return` in it
 * returns from the function around it. */
int ast_is_trailing_block(const ASTNode* n);

/* A child of a function definition that declares one of its parameters: a
 * name, or a clause's pattern (a literal, a struct, a list or a cons), in
 * the order a call's arguments bind them. Guards and contracts sit among
 * them and are not. */
int ast_is_param_node(const ASTNode* n);

/* Parameter position `pos` of the definition `fn`, or NULL. */
ASTNode* ast_param_at(const ASTNode* fn, int pos);

/* Structural equality of two definitions, or two expressions: node kind,
 * name, annotation, bit width, type and children, one for one: what the
 * program's text says, not where it says it. Struct-typed fields compare by
 * name, as the language does; a differing nested struct is reported when IT
 * is merged. */
int ast_defs_equal(const ASTNode* a, const ASTNode* b);

/* #2766: is `n` a function of its own, whose `return`s return from it and
 * not from the function it is written in? A closure is, a trailing block is
 * not, and a quote's body is not its enclosing function's either (it is a
 * tree, docs/quote.md). Every walk that collects a function's returns
 * (whether one gives a value, which type, whether it is a heap string)
 * stops at these nodes and goes on into a trailing block, so a return there
 * counts as the function's everywhere the others do. */
int ast_is_own_function(const ASTNode* n);

/* Does `node` hold a `return` of a value (not one of a function of its own,
 * not a `return print...`)? */
int ast_has_value_return(const ASTNode* node);
/* Does every `return` of a value in `node` give a literal of AST kind `lit`
 * (`none`, `null`), and is there one? */
int ast_returns_only_literal(const ASTNode* node, ASTNodeType lit);
/* #3068: does some `return` of a value in `node` give a literal of kind
 * `lit`? */
int ast_returns_literal(const ASTNode* node, ASTNodeType lit);
/* Does a slot of type `t` take `null`: a pointer, a string, a closure or a
 * C function pointer, a slice, or a `fn?` (#3077)? */
int ast_type_takes_null(const Type* t);

/* #3061, #3063: the one result of a clause set, from its clauses' (`nodes`,
 * in program order), as an if-expression's arms join (branch_join_type). A
 * type a clause writes is the set's, and an inferred clause must fit it. An
 * inferred clause that gives only `null` takes the pointer, string or
 * closure type beside it; one still unknown that gives only `none` joins
 * the others' `T` as `T?`. The checker settles a set by it and reports a
 * failure; the early inference pass settles a set by it before calls are
 * typed, and leaves a failure to the checker. */
typedef enum {
    CLAUSE_JOIN_OK,
    CLAUSE_JOIN_WAIT,        /* a clause's result is still to be inferred */
    CLAUSE_JOIN_NO_VALUE,    /* no clause gives a value */
    CLAUSE_JOIN_APART,       /* two results no one type holds */
    CLAUSE_JOIN_UNFIT,       /* a result the written type does not hold */
    CLAUSE_JOIN_NULL_APART,  /* `null` beside a type that does not take it */
    CLAUSE_JOIN_NULL_UNFIT,  /* `null` beside a written type that does not take it */
    CLAUSE_JOIN_NONE_ONLY,   /* every clause that gives a value gives `none` */
    CLAUSE_JOIN_NONE_APART,  /* `none` beside a type no optional holds */
    CLAUSE_JOIN_NONE_UNFIT   /* `none` beside a written type that is no optional */
} ClauseJoinStatus;

typedef struct {
    ClauseJoinStatus status;
    Type* join;        /* OK: the set's result; a failure: the join so far. Fresh. */
    ASTNode* join_at;  /* the clause that gave the join so far */
    ASTNode* at;       /* a failure: the clause it is reported at */
    Type* other;       /* APART, UNFIT: that clause's result (borrowed) */
    ASTNode* written;  /* the clause that writes the result type, or NULL */
    ASTNode* recurse_at; /* NONE_ONLY: a clause that only calls the set, or NULL */
} ClauseJoin;

void clause_set_join(ASTNode* const* nodes, int count, ClauseJoin* out);

/* #4262: the parameter that gives position `pos` of a function its default
 * argument, or NULL when none does, and in `owner` (when not NULL) the
 * clause it is of. `nodes` are the function's clauses in program order, one
 * for a single definition. A default is the function's, whichever clause is
 * written with it, and of two the later clause's is taken. The checker fills
 * calls by it and a library's catalog records it, so the two agree. */
ASTNode* clause_set_default_param(ASTNode* const* nodes, int count, int pos, ASTNode** owner);
/* Is clause `cl` one clause_set_join gives the set's result to: one that
 * gives a value, the `none` and `null` ones and one that only calls the set
 * included? */
int clause_takes_set_result(const ASTNode* cl);

/* Whether some arm of the `match` `m` runs for every value it can match: it
 * has a `_` arm, or it covers its subject's type. A match over an enum or a
 * sum covers it (the checker rejects one that misses a case), as do `none`
 * and `some(v)` over an optional, `true` and `false` over a bool, and `[]`
 * with `[h|t]` over a list, and a struct pattern that tests no field
 * (#2992). Reads the subject's type, so it is asked once the subject is
 * checked. */
int ast_match_covers(const ASTNode* m);

/* #2988, #2992: does the struct pattern `p` (a clause's parameter or a
 * match arm) test anything: a field it matches against a literal, or a
 * struct pattern over a field that does? One that does not takes every
 * value of its struct. */
int ast_struct_pattern_tests(const ASTNode* p);

/* #2146: the lane index `.x` / `.y` / `.z` / `.w` names on a vector type,
 * or -1 when the name is not a lane accessor or the type has too few lanes
 * (`.z` on an f64x2). One table, so the typechecker and codegen cannot
 * disagree about what `v.z` means. */
int lane_accessor_index(TypeKind kind, const char* field);
/* #4081: the 256-bit lane types (f32x8, i32x8, f64x4, i64x4): one AVX
 * register where the build or a @target("avx2") region gives AVX2, two
 * 128-bit halves (a struct) elsewhere, so every operation goes through a
 * helper. Their helpers' prefix (`_ae_<prefix>_add`), and the C scalar a
 * splat converts a scalar operand to; NULL for any other kind. */
const char* lane_wide_prefix(TypeKind kind);
const char* lane_wide_scalar(TypeKind kind);

// ASTNode.annotation is a single string shared by several independent markers
// (`c_symbol:NAME`, `varargs`, `heap_return`, `c_import`), joined with `;`.
// `;` never appears in a C identifier, so the set splits unambiguously.
// Always add through annotation_add_marker: assigning the slot directly drops
// any marker already there, which silently changes behaviour (a variadic
// `@heap` extern would stop being variadic).
int annotation_has_marker(const char* annotation, const char* marker);
char* annotation_add_marker(char* annotation, const char* marker);

/* #2993: is `m` a `match` that is an operand of an expression (of an
 * operation, a call, a condition, an interpolation)? The checker marks each
 * one it types as an expression; a bound or returned `match`, an arm's, and
 * a statement are the statement's own. */
int ast_match_is_operand(const ASTNode* m);
int ast_struct_param_written(const ASTNode* n, const char* pname);
int ast_pushes_name(const ASTNode* n, const char* name);

/* #2496: the value a `match` arm body yields when the match is an
 * expression, or NULL when it yields none and leaves the result as it was.
 * An expression body yields itself. A `{ ... }` block yields its last
 * statement when that is a value: an expression that is neither an
 * assignment nor a call with no value, or a nested `match` (whose arms then
 * yield for the outer one). A print, a return, a binding, or a block ending
 * in one yields nothing. One rule, so the typechecker and codegen cannot
 * disagree about what an arm yields. */
ASTNode* match_arm_value(ASTNode* body);

// Utility functions
ASTNode* create_literal_node(Token* token);
ASTNode* create_identifier_node(Token* token);
ASTNode* create_binary_expression(ASTNode* left, ASTNode* right, Token* operator);
ASTNode* create_unary_expression(ASTNode* operand, Token* operator);

#endif
