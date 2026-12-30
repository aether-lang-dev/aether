#ifndef TYPECHECKER_H
#define TYPECHECKER_H

#include <stdio.h>   /* FILE — used by emit_effects_json (#889) */
#include "../ast.h"

typedef struct Symbol {
    char* name;
    Type* type;
    int is_actor;
    int is_function;
    int is_state;
    int is_module_alias;        // Indicates this is a module alias
    char* alias_target;         // The actual module name for aliases
    ASTNode* node;  // Pointer to AST node (for structs, functions, etc.)
    int type_inferred;          // 1 if this binding's type was inferred
                                // from a bare `x = expr` declaration (no
                                // annotation) and is a 32-bit int — drives
                                // the #698 silent-narrowing guard.
    int width_explicit;         // #869: 1 if this binding was declared with an
                                // EXPLICIT integer-type annotation (`uint64 v
                                // = 0`). Set once at declaration and never
                                // cleared by the width-inference pass (unlike
                                // `type`/`type_inferred`, which it mutates), so
                                // a later bare re-bind can preserve the declared
                                // width instead of re-narrowing it.
    // #2124: for a local the early inference pass parks in its flat table,
    // the function (or main / closure) body it was bound in. A later
    // binding of the same name in the SAME body widens the entry (the
    // hoisted-local join); one from another body replaces it, as it
    // always did — names are reused freely across functions.
    void* inferred_in;
    /* #4252: for the same pass, the block being walked that bound this local
     * first (InferenceContext.body_id), or 0 once it has ended, and
     * whether `type` is that block's and not the join of its bindings. */
    unsigned open_in;
    int open_narrowed;
    // #2173: which type-inference walk added this symbol (0: none). A walk
    // may refine only the symbols it added itself; anything else it must
    // shadow, because the unwind at its end can remove what it added but not
    // restore what it overwrote. A stamp makes that check O(1) where walking
    // the scope's list made rebinding quadratic in a function's locals.
    unsigned walk_id;
    // #2186: a local the typechecker bound in an enclosing scope because it
    // was first bound in an `if` arm or loop body and codegen hoists it
    // there (hoist_if_branch_vars / hoist_loop_vars). A binding of it in a
    // sibling branch or loop body is judged by codegen's sibling check,
    // which knows the joined type; this only makes the name readable after
    // the block.
    int branch_hoisted;
    // #3070: a hoisted local one of whose bindings writes its number type
    // (`uint64 x = 7`): that is its type, and a binding of a value it does
    // not hold, in another branch or loop body, is refused.
    // HOIST_BY_SLOT: its type is what a tuple's name gives it (#4267), and a
    // number that one does not hold joins with it.
    int hoist_written;
    // A hoisted slice that another branch or loop body binds with other
    // elements: that type as a message spells it (interned), else NULL. Each
    // body reads its own binding; a read after them would take one's buffer
    // for the other's, and is refused.
    const char* hoist_apart;
    // #2683: a hoisted local named after a function, not yet bound in source
    // order. A local's scope starts after its initializer, so until the
    // checker reaches its first binding the name is still the function's:
    // lookups pass over it. Cleared at that binding.
    int hoist_pending;
    // #2516: a `const` (not a module `var`): its elements cannot be written.
    int is_const;
    // #2745: for a local the early inference pass binds to a closure
    // literal, that literal, so a call through the local has the literal's
    // result (none while its bindings disagree, as the checker's #2460
    // rule). Kept off `type`, which is cloned into the AST: a function
    // returning the local must not inherit it.
    struct ASTNode* inferred_closure;
    // docs/quote.md: a local-scope binding made by a bare `g = expr` write to
    // the program-level `var g`. It is the global (codegen writes the
    // static), so a quote reading `g` after it captures the global.
    int global_write;
    // A file-scope name the program's selective or glob import bound
    // (`import std.string (*)` binds `length`). A module's merged body
    // never sees one. A name the import found already bound to a function
    // (the builtin `free`, which std.string's glob also names) is not the
    // import's, and stays visible to every module.
    int import_bound;
    // The spawner the compiler makes for an actor (`spawn_W` for `W`).
    int is_actor_spawner;
    // #4022: a local whose first binding is the `null` literal. Such a local
    // is a `ptr` until a string binding follows, which may then take it as a
    // string (`s = null` then `s = "x"`); one first bound to a real pointer
    // may not (it would become a string place, which copies the pointer).
    int null_bound;
    struct Symbol* next;
    // #2007: chain within the scope's hash bucket. A symbol is at the head
    // of its bucket chain exactly when it is the newest of its name in the
    // scope, which is the one lookup_symbol_local must return.
    struct Symbol* hash_next;
} Symbol;

// Linked list of identifier names, used for hide / seal-except sets.
typedef struct NameNode {
    char* name;
    struct NameNode* next;
} NameNode;

typedef struct SymbolTable {
    Symbol* symbols;
    struct SymbolTable* parent;
    // #2007: hash index over `symbols`, so a lookup is O(1) rather than a
    // walk of the whole list. The file scope holds every top-level function,
    // and every identifier resolution that misses a local scope walked it,
    // which made type checking quadratic in the number of functions. Kept in
    // step with `symbols` by add_symbol / add_module_alias / pop_symbol;
    // nothing else may splice the list. NULL until the scope has enough
    // symbols for the index to pay for itself.
    Symbol** buckets;
    int bucket_count;
    int symbol_count;
    // Hide / seal directives that apply to this scope. They affect
    // lookups that would otherwise resolve to the parent chain — local
    // bindings in `symbols` are always visible regardless.
    NameNode* hidden_names;       // names blocked from outer scopes
    NameNode* seal_whitelist;     // if non-NULL, ONLY these names may resolve to outer scopes
    int is_sealed;                // 1 if a `seal except` directive is in effect (whitelist may be empty)
    // 1 on a function's (or main's) own scope: its parameters and the
    // locals hoisted to its top. A `seal except` on the body block right
    // beneath it admits these, as a closure's seal admits its own
    // parameters: they are the body's own names, not ambient ones.
    int binds_body;
    // A scope whose new bindings codegen declares as C variables of their
    // own, in a C scope of their own: a for loop's init (#2734). Beneath a
    // `hide` or `seal except` such a binding is a fresh local even when the
    // directive hides a local of the same name (hide_blocks_outer_local).
    int declares_fresh;
    // Issue #243 sealed scopes, #2614: when this scope (or any ancestor)
    // is code cloned in from a module by module_merge_into_program, the
    // registered name of that module (the node's origin_module, which
    // outlives the table); NULL for the program's own code. A merged body
    // resolves a qualified `ns.name` against the imports of the module it
    // was written in (a cloned `client_post_json` reaches `json.stringify`
    // because std.http.client imports std.json, though the user never
    // did), and only those: a namespace some OTHER module of the program
    // imports is not visible to it, exactly as `ae check` of the module
    // sees it. User code (NULL) resolves against the imports the user
    // wrote. Propagated from parent in create_symbol_table.
    const char* merged_from;
    // Issue #333 DSL block receiver scoping: when this scope is the
    // body of a trailing closure bound to a member-access call
    // (`receiver.method(args) { body }`), this names the receiver's
    // namespace (or struct type) so unqualified calls inside `body`
    // can fall back to `<dsl_receiver>_<name>` before erroring as
    // undefined. NULL when the scope is not a DSL block body.
    // Resolution order in lookup_symbol: local, then this fallback,
    // then parent chain. Local definitions still win; existing
    // qualified calls and selective imports unchanged.
    char* dsl_receiver;
} SymbolTable;

// Symbol table functions
SymbolTable* create_symbol_table(SymbolTable* parent);
void free_symbol_table(SymbolTable* table);
void add_symbol(SymbolTable* table, const char* name, Type* type, int is_actor, int is_function, int is_state);
Symbol* lookup_symbol(SymbolTable* table, const char* name);
/* The declaration of a type a value already has, hide / seal not asked:
 * they restrict the names a block writes, not its values' types. */
Symbol* lookup_type_symbol(SymbolTable* table, const char* name);
Symbol* lookup_symbol_local(SymbolTable* table, const char* name);
/* docs/quote.md: the program-level `const NAME`, or NULL. */
ASTNode* tc_program_const(const char* name);
/* docs/quote.md: the program-level `var NAME` (a global variable), or NULL. */
ASTNode* tc_program_global_var(const char* name);
/* What `name` is at file scope, the table `file`, to code whose scope is
 * `from`: NULL when `from` is a module's body and the name is the
 * program's. */
Symbol* tc_file_symbol(const SymbolTable* from, SymbolTable* file, const char* name);
/* #3835: the program's top-level name index, while typecheck_program runs.
 * Each answers 1 with the first declaration of its kind (NULL for none) as
 * a walk of the program's children would, or 0 when the index does not
 * answer for `program` (the caller walks): the first `const` or `var` named
 * `name` with an initializer, and the child index of the first enum with a
 * member spelled `qualified` (`<Enum>_<Member>`, -1 for none). */
int tc_program_names_valued(ASTNode* program, const char* name, ASTNode** out);
int tc_program_names_enum_at(ASTNode* program, const char* qualified, int* at);
/* #3835: `node` was just inserted into `program`'s children at `at`; the
 * index takes it in, or is rebuilt at its next probe. */
void tc_names_inserted(ASTNode* program, ASTNode* node, int at);
/* #3835: `program`'s children were reordered; the index is rebuilt at its
 * next probe. */
void tc_names_reordered(ASTNode* program);
/* #3835: index `program` now (typecheck_program does, for the program it
 * checks), and stop indexing. */
void tc_names_begin(ASTNode* program);
void tc_names_end(void);
/* #2007: unlink and free the newest symbol of `table`. The one way to remove
 * a symbol, so the hash index stays in step with the list. */
void pop_symbol(SymbolTable* table);

// Hide / seal directive helpers
void scope_hide_name(SymbolTable* table, const char* name);
void scope_seal_except(SymbolTable* table, const char* name);
int  scope_name_is_hidden(SymbolTable* table, const char* name);
int  scope_name_in_whitelist(SymbolTable* table, const char* name);

// Module alias functions
void add_module_alias(SymbolTable* table, const char* alias, const char* module_name);
Symbol* resolve_module_alias(SymbolTable* table, const char* name);
Symbol* lookup_qualified_symbol(SymbolTable* table, const char* qualified_name);

// Namespace-visibility helper (issue #243, #2614). Returns 1 if a
// qualified call `<name>.<member>` is allowed from a scope whose `table`
// is passed in. A merged-body scope (table->merged_from) sees its own
// module and the modules that module imports; user code sees the modules
// the user imported.
int is_visible_namespace(const char* name, SymbolTable* table);
/* Issue #333: the receiver a member-access call's trailing block resolves
 * its bare calls through (`<receiver>_<name>`, see lookup_symbol): the
 * namespace `ns` of `ns.f(...)` when `table` sees it, else the struct type
 * of the value `v` of `v.f(...)`. NULL when the call names no receiver; the
 * result is interned, as long as it is (#3569). Shared by the checker, which
 * stamps the block with it, the settle of which functions return a value,
 * and the inference pass, so the three resolve such a call alike. */
const char* dsl_receiver_of_call(ASTNode* call, SymbolTable* table);
/* Is `name`, where `table` is, bound by the program itself: a local, a
 * parameter, a name an enclosing block binds, or the program's own
 * top-level function, type, constant or `var`? Such a name shadows a DSL
 * block's receiver (#333); a builtin or a name an import bound does not. */
int dsl_name_is_programs(SymbolTable* table, const char* name);
/* Is `name` a builtin codegen lowers by name (`println`, `exit`, `sleep`,
 * ...)? Such a name belongs to no module and needs no import. */
int is_builtin_function_name(const char* name);
/* Is a call of `name` with `args` arguments lowered as that builtin? */
int is_builtin_call_name(const char* name, int args);
/* Would a call of the function, builder or extern `def` by its bare name, with
 * a number of arguments it takes, be lowered as that builtin? */
int definition_takes_builtin_name(ASTNode* def);

// Type checking functions
int typecheck_program(ASTNode* program);
/* #4112: `decl`, of a compiled package's stub, is off the tree: it holds by
 * value the type `missing`, which the program does not declare. `module` is
 * the stub's module, or NULL for the copy merged into the program. Keeps the
 * node, so a call of it says why it is not there. */
void typecheck_note_unavailable(ASTNode* decl, const char* module, const char* missing);
int typecheck_node(ASTNode* node, SymbolTable* table);
int typecheck_actor_definition(ASTNode* actor, SymbolTable* table);
int typecheck_function_definition(ASTNode* func, SymbolTable* table);
int typecheck_struct_definition(ASTNode* struct_def, SymbolTable* table);
int typecheck_statement(ASTNode* stmt, SymbolTable* table);
int typecheck_expression(ASTNode* expr, SymbolTable* table);
int typecheck_binary_expression(ASTNode* expr, SymbolTable* table);
int typecheck_function_call(ASTNode* call, SymbolTable* table);

/* #2976: `aetherc --emit=short-names`. Before typecheck_program, name the
 * file whose calls are reported; after it, print each call written
 * `ns.ns_x(...)` whose short form `ns.x` reaches the same declaration, one
 * line `LINE:COLUMN:ns_x:x` per call (the position of the call's callee). */
void typecheck_report_short_names(const char* entry_file);
void typecheck_print_short_names(FILE* out);
/* `aetherc --check` (`ae check`): warn on each such call instead (W1006). */
void typecheck_warn_short_names(void);

// Type inference functions
Type* infer_type(ASTNode* expr, SymbolTable* table);
/* The function a parser-tagged method call will be rewritten to, or NULL. */
char* ufcs_callee(ASTNode* call, SymbolTable* symbols, SymbolTable* table);
Type* infer_binary_type(ASTNode* left, ASTNode* right, AeTokenType operator);
Type* infer_unary_type(ASTNode* operand, AeTokenType operator);

// Type compatibility functions
int is_type_compatible(Type* from, Type* to);

/* #1300: what a call does to the memory its argument `i` points at (see
 * typechecker.c). */
#define TC_ARG_FREES 2
#define TC_ARG_MOVES 1
int tc_call_arg_effect(ASTNode* program, ASTNode* call, int i, int* into);
/* #4029: whether the callee of `call` keeps its argument `i` (a `@keep`
 * parameter, an extern's `@retain` one, a function type's `@keep`). */
int tc_call_arg_keeps(ASTNode* program, ASTNode* call, int i);
/* #4029: whether `call` is C's free (the builtin, `heap.free`, an extern
 * bound to free) rather than a function with a `@frees` parameter. */
int tc_call_is_c_free(ASTNode* program, ASTNode* call);

/* The parameter of the Aether function a direct `call` names that its
 * argument `i` fills, or NULL (a call through a value, an extern, a
 * builtin). `*keep` is set when it is declared `@keep`. */
ASTNode* tc_call_aether_param(ASTNode* program, ASTNode* call, int i, int* keep);

/* #3142: whether `t` is an owned pointer type (`type T = owned ptr drop f`),
 * and the C function that releases a value of it (NULL when not owned). */
int tc_type_is_owned(const Type* t);
const char* tc_owned_drop_c(const Type* t);
/* #2499: did the program convert a `ptr` into a closure (`fn`) anywhere?
 * Such a closure may have been made outside the program, so codegen does
 * not assume it borrows its arguments. Reset by typecheck_program. */
int typecheck_ptr_to_closure_seen(void);
int is_assignable(Type* from, Type* to);
int is_callable(Type* type);

// Utility functions
AeTokenType get_token_type_from_string(const char* str);

// Error reporting
void type_error(const char* message, int line, int column);
void type_warning(const char* message, int line, int column);

/* Source body for a direct call, using the effect walk's visibility rules. */
ASTNode* typecheck_direct_callee(ASTNode* program, ASTNode* caller, ASTNode* call);

// #889: emit the DERIVED per-function effect/purity analysis as JSON to `out`.
// For each top-level user function, reports the whole-program transitive
// capability reachability (fs/net/os) and purity — computed from the call
// graph + capability classification, NOT from author-written @no_* tags (which
// an attacker could simply omit). Fail-closed: a function that transitively
// reaches a raw `extern` is treated as reaching every capability (`"extern":
// true`), matching how the `--with=` gate treats unclassifiable externs.
// Consumed by external auditors (e.g. aeb's supply-chain veto).
void emit_effects_json(FILE* out, ASTNode* program);

#endif
