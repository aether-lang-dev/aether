#include "codegen_internal.h"
#include "../analysis/return_from.h"
#include "../aether_error.h"
#include "../analysis/missing_return.h"

// True when this function definition is annotated `@c_callback`.
// The annotation (#235) marks a function as having a stable, externally-
// visible C symbol so it can be passed across module boundaries to C
// externs that take function pointers (HTTP route handlers, signal
// handlers, qsort comparators, libcurl callbacks).
int is_c_callback(ASTNode* func) {
    return func && func->annotation &&
           strncmp(func->annotation, "c_callback:", 11) == 0;
}

/* Imported functions are private to each translation unit so linkers that
   reject duplicate symbols (macOS ld64) do not see one copy per importer.
   Trailing-underscore names are the file-local convention (#279).
   @c_callback overrides both: that symbol must stay externally addressable.

   Top-level functions keep external linkage. Making them static would also
   have solved the libaether collisions in #1366, but it breaks the #703
   guarantee that an Aether-owned definition matches a force-included C
   header, so collisions are resolved by renaming instead (see
   rename_extern_colliding_functions). */
int fn_has_internal_linkage(ASTNode* func) {
    if (!func || is_c_callback(func)) return 0;
    if (func->is_imported) return 1;
    if (func->value) {
        size_t n = strlen(func->value);
        if (n > 0 && func->value[n - 1] == '_') return 1;   /* #279 */
        /* --emit=obj with --export: every function but the exported ones. */
        if (codegen_obj_scope() && !codegen_obj_exported(ast_written_name(func))) return 1;
    }
    return 0;
}

/* --emit=obj with --export (codegen.h). The list as aetherc received it,
 * ",a,b," so a lookup is one strstr. */
static char* g_obj_exports = NULL;

void codegen_set_obj_exports(const char* csv) {
    free(g_obj_exports);
    g_obj_exports = NULL;
    if (!csv || !*csv) return;
    size_t n = strlen(csv);
    g_obj_exports = malloc(n + 3);
    if (!g_obj_exports) return;
    g_obj_exports[0] = ',';
    memcpy(g_obj_exports + 1, csv, n);
    g_obj_exports[n + 1] = ',';
    g_obj_exports[n + 2] = '\0';
}

int codegen_obj_scope(void) { return g_obj_exports != NULL; }

int codegen_obj_exported(const char* name) {
    if (!g_obj_exports || !name) return 0;
    char key[512];
    int w = snprintf(key, sizeof(key), ",%s,", name);
    if (w < 0 || (size_t)w >= sizeof(key)) return 0;
    return strstr(g_obj_exports, key) != NULL;
}

/* #2123: a small, loop-free, non-recursive function with internal
 * linkage is emitted `static inline`. Every Aether function reached C as
 * plain `static`, and at -O2 gcc's budget for a function not declared
 * inline (max-inline-insns-auto, 15 insns) left the small value-returning
 * maths of a physics engine — a 3x3 product, a quaternion rotation, a
 * 3x3 solve — out of line: 1.6x on a joint-grid solve against the same
 * functions marked inline. `inline` on a static function is a hint that
 * raises the budget to max-inline-insns-single (200); the function keeps
 * its address and its semantics. Only internal-linkage functions
 * qualify: `inline` on an external C99 function changes what the
 * translation unit must provide. */
static int fn_body_is_small_leaf(ASTNode* n, const char* self, int* budget) {
    if (!n) return 1;
    if (n->type == AST_WHILE_LOOP || n->type == AST_FOR_LOOP || n->type == AST_CLOSURE ||
        n->type == AST_MATCH_STATEMENT) return 0;
    if (n->type == AST_FUNCTION_CALL && n->value && self && strcmp(n->value, self) == 0) return 0;
    if (--*budget < 0) return 0;
    for (int i = 0; i < n->child_count; i++) {
        if (!fn_body_is_small_leaf(n->children[i], self, budget)) return 0;
    }
    return 1;
}

static int fn_body_inlinable(ASTNode* func) {
    if (!func || func->child_count == 0) return 0;
    ASTNode* body = func->children[func->child_count - 1];
    if (!body || body->type != AST_BLOCK) return 0;
    int budget = 160;   /* AST nodes — a 3x3 matrix product is ~120 */
    return fn_body_is_small_leaf(body, func->value, &budget);
}

int fn_is_inline_candidate(ASTNode* func) {
    if (!func || !fn_has_internal_linkage(func) || is_c_callback(func)) return 0;
    return fn_body_inlinable(func);
}

/* #3849: `@inline` is the programmer's statement, not a heuristic's: the
 * function is `static AETHER_ALWAYS_INLINE` (inline + always_inline under
 * GCC and Clang, __forceinline under MSVC), which C honours at every -O
 * level. Internal linkage is what lets C drop the out-of-line copy where no
 * one takes the function's address. */
int fn_is_forced_inline(const ASTNode* func) {
    return func && func->type == AST_FUNCTION_DEFINITION && func->is_inline;
}

/* An @inline function that keeps an external symbol: a program's own
 * function (#703: a force-included C header may declare it), a @c_callback
 * (C binds it by name; weak, which C does not inline) or a library's
 * export. Its body is a static always-inline function of its own, and its
 * name an external definition that calls it, so the symbol, its linkage
 * and its ABI are what they were. */
int fn_inline_split(ASTNode* func) {
    return fn_is_forced_inline(func) && !fn_has_internal_linkage(func);
}

const char* fn_inline_body_name(ASTNode* func) {
    const char* cb = c_callback_symbol(func);
    return cg_internf("%s__aether_inline", cb ? cb : safe_c_name(func->value));
}

/* How many calls of `name` one evaluation of `n` makes at most: the branches
 * of an if-expression are alternatives, and a closure's body runs when it is
 * called. */
static int calls_in_one_pass(const ASTNode* n, const char* name) {
    if (!n || n->type == AST_CLOSURE) return 0;
    int calls = n->type == AST_FUNCTION_CALL && n->value && strcmp(n->value, name) == 0;
    if (n->type == AST_IF_EXPRESSION && n->child_count > 1) {
        int most = 0;
        for (int i = 1; i < n->child_count; i++) {
            int c = calls_in_one_pass(n->children[i], name);
            if (c > most) most = c;
        }
        return calls_in_one_pass(n->children[0], name) + most;
    }
    for (int i = 0; i < n->child_count; i++) calls += calls_in_one_pass(n->children[i], name);
    return calls;
}

/* 1 when statement `n`, the last its function runs if `last`, may end the
 * function in one call of itself: `return f(x)`, `return 1 + f(x)`, or
 * `f(x)` as the last statement. The C compiler makes a loop of such a
 * function, one with no loop in the source. Not `return f(a) + f(b)`, which
 * uses stack whatever the C compiler does. */
static int ends_in_own_call(const ASTNode* n, const char* name, int last) {
    if (!n || n->type == AST_CLOSURE) return 0;
    switch (n->type) {
        case AST_RETURN_STATEMENT:
            return calls_in_one_pass(n, name) == 1;
        case AST_FUNCTION_CALL:
        case AST_EXPRESSION_STATEMENT:
            return last && calls_in_one_pass(n, name) == 1;
        default:
            break;
    }
    for (int i = 0; i < n->child_count; i++) {
        /* Of a block only the last statement is the function's last; of
         * the other statements any branch may be. */
        int is_last = last && (n->type != AST_BLOCK || i == n->child_count - 1);
        if (ends_in_own_call(n->children[i], name, is_last)) return 1;
    }
    return 0;
}

/* The safe point of a program that puts deadlines on its own code
 * (std.deadline): one relaxed load until the first is set. */
void emit_limit_poll(CodeGenerator* gen) {
    print_line(gen, "if (atomic_load_explicit(&aether_caps_armed, memory_order_relaxed)) aether_limit_poll();");
}

int calls_anything(const ASTNode* n) {
    if (!n) return 0;
    if (n->type == AST_FUNCTION_CALL) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (calls_anything(n->children[i])) return 1;
    return 0;
}

/* What a function checks before its body runs, beside its `requires`:
 * whether its stack is nearly used up (--stack-check), and, where it is a
 * loop in all but its source, what a loop head checks: the yield of
 * --preempt, and under --emit=lib the safe point that lets a call's deadline
 * or cancel end it. Outside a library call there is no loop to break out
 * of, so the poll's answer is not used. */
static void emit_entry_checks(CodeGenerator* gen, ASTNode* func, ASTNode* body) {
    if (!body || !func->value) return;
    if (gen->stack_check && calls_anything(body)) {
        char shown[256];
        print_line(gen, "AETHER_STACK_CHECK(\"%s\");", ast_source_name(func, shown, sizeof(shown)));
    }
    if ((gen->preempt_loops || gen->emit_lib || gen->own_deadlines) && ends_in_own_call(body, func->value, 1)) {
        if (gen->preempt_loops) {
            print_line(gen, "if (--_aether_reductions <= 0) { _aether_reductions = 10000; sched_yield(); }");
        }
        if (gen->emit_lib) {
            print_line(gen, "if (AETHER_RT_DATA_PRESENT(aether_caps_armed) && atomic_load_explicit(&aether_caps_armed, memory_order_relaxed)) (void)aether_exec_poll();");
        } else if (gen->own_deadlines) {
            emit_limit_poll(gen);
        }
    }
}

/* #4187: a recursive function gains from being private to its unit. C may
 * then give it parameters and registers of its own choosing and unroll it
 * into itself; an external one it must call as any other unit would. On
 * tree-shaped work that is 1.1x to 1.8x, and nothing for a function that
 * does not call itself, whose callers C already takes it into. The symbol
 * has to stay (#703: a force-included C header may declare it, and C may
 * call it), so the body moves to a static function and the symbol calls it.
 *
 * Not for one that is static already, an @inline one, a @c_callback (weak),
 * a variadic one (its arguments cannot be passed on), nor under --units,
 * where the unit that defines a function is not the only one calling it. */
static int g_divided = 0;

void codegen_set_divided(int divided) { g_divided = divided; }

int fn_own_body_split(CodeGenerator* gen, ASTNode* func) {
    if (g_divided || !gen || !gen->program || !func || func->type != AST_FUNCTION_DEFINITION || !func->value)
        return 0;
    if (fn_is_forced_inline(func) || fn_has_internal_linkage(func) || is_c_callback(func)) return 0;
    if (annotation_has_marker(func->annotation, "varargs")) return 0;
    return program_fn_calls_itself(gen->program, func);
}

const char* fn_own_body_name(ASTNode* func) {
    return cg_internf("%s__aether_body", safe_c_name(func->value));
}

// Returns the C symbol bound by a `@c_callback` annotation.
//   `@c_callback("name") foo(...)` — uses "name" verbatim.
//   `@c_callback foo(...)`         — falls back to func->value, which
//                                    after the module merger is the
//                                    namespace-prefixed form (e.g.
//                                    `vcr_dispatch`). That's the safe
//                                    default — no symbol collisions
//                                    between modules — and callers who
//                                    want an unmangled symbol opt in
//                                    explicitly with the parenthesised
//                                    form.
// Returns NULL when the function is not @c_callback-annotated.
const char* c_callback_symbol(ASTNode* func) {
    if (!is_c_callback(func)) return NULL;
    const char* tag = func->annotation + 11;
    return (tag && tag[0]) ? tag : ast_written_name(func);
}

/* #2664: the @c_callback definition behind the function `fn`: `fn` itself
 * when annotated, or, for a function written as several clauses, the first
 * annotated clause, which binds the symbol of the whole set (its
 * dispatcher's); NULL when none is. */
ASTNode* fn_c_callback_def(CodeGenerator* gen, ASTNode* fn) {
    const DefClauses* dc = gen ? fn_def_clause_set(gen->program, fn) : NULL;
    if (!dc) return is_c_callback(fn) ? fn : NULL;
    /* The index found it once (#2897): a scan per clause was quadratic. */
    return dc->c_callback;
}

// Look up a top-level @c_callback function by its current AST value
// (post-merge: the prefixed `<ns>_<name>` form for imported callbacks;
// the bare name for in-file ones) and return the C symbol it's bound
// to. Returns NULL when no such callback exists, so the caller can
// fall through to the default identifier-emission path.
//
// #2007: through the program index. This is asked for every identifier
// emitted, and a scan of the top level each time made codegen quadratic
// in the number of functions.
const char* lookup_c_callback_symbol(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->program || !name) return NULL;
    ProgramIndex* ix = program_index(gen->program);
    return ix ? strmap_get(&ix->c_callbacks, name) : NULL;
}

// The C symbol bound by `@extern("c_symbol")`, interned (whole however
// long, #2539), or NULL when `ext` was not declared via `@extern`
// (annotation begins with "c_symbol:"). The stored annotation is
// `c_symbol:NAME` for a plain `@extern` and `c_symbol:NAME;varargs`
// when the `@extern` declaration also carries a trailing `...`; the
// `;` delimiter never occurs inside a C identifier, so only NAME is
// taken regardless.
const char* extern_c_symbol(const ASTNode* ext) {
    if (!ext || !ext->annotation) return NULL;
    if (strncmp(ext->annotation, "c_symbol:", 9) != 0) return NULL;
    const char* s = ext->annotation + 9;
    const char* semi = strchr(s, ';');
    size_t n = semi ? (size_t)(semi - s) : strlen(s);
    return cg_intern_n(s, n);
}

// Is `ext` a variadic extern? True for the bare
// `extern foo(fmt: string, ...)` form and for the
// `@extern("sym") foo(fmt: string, ...)` form (annotation
// "c_symbol:NAME;varargs"). Delimiter-aware, so a C symbol that merely
// contains the substring "varargs" can never be misread as variadic.
static int extern_is_varargs(const ASTNode* ext) {
    if (!ext) return 0;
    return annotation_has_marker(ext->annotation, "varargs");
}

// `@c_import` (#1239): the prototype belongs to a C header, so emit none.
static int extern_is_c_import(const ASTNode* ext) {
    if (!ext) return 0;
    return annotation_has_marker(ext->annotation, "c_import");
}

static int extern_name_is_libc_conflict(const char* name);

// Register an extern function's parameter types for call-site cast emission.
// Called whenever generate_extern_declaration() processes a function.
void register_extern_func(CodeGenerator* gen, ASTNode* ext) {
    if (!ext || !ext->value) return;

    // Grow registry if needed
    if (gen->extern_registry_count >= gen->extern_registry_capacity) {
        int new_cap = gen->extern_registry_capacity * 2 + 8;
        void* new_reg = realloc(gen->extern_registry,
            (size_t)new_cap * sizeof(*gen->extern_registry));
        if (!new_reg) return;  // OOM: skip registration
        gen->extern_registry = new_reg;
        gen->extern_registry_capacity = new_cap;
    }

    int idx = gen->extern_registry_count++;
    gen->extern_registry[idx].name = strdup(ext->value);
    /* #3546: the first entry of a name is the one a lookup finds. */
    if (!strmap_has(&gen->extern_registry_index, ext->value))
        strmap_put(&gen->extern_registry_index, ext->value, (void*)(intptr_t)(idx + 1));
    gen->extern_registry[idx].c_name = NULL;
    // @extern("c_symbol") rebinds the call-site emission to a chosen
    // C symbol while keeping the Aether-side name in the namespace.
    {
        const char* c_sym = extern_c_symbol(ext);
        if (c_sym) {
            gen->extern_registry[idx].c_name = strdup(c_sym);
        }
    }
    gen->extern_registry[idx].param_count = ext->child_count;
    gen->extern_registry[idx].is_variadic = extern_is_varargs(ext);
    gen->extern_registry[idx].header_owned =
        extern_is_c_import(ext) ||
        extern_name_is_libc_conflict(gen->extern_registry[idx].c_name
                                         ? gen->extern_registry[idx].c_name : ext->value);
    gen->extern_registry[idx].ret_type = ext->node_type;
    gen->extern_registry[idx].ret_aether = annotation_has_marker(ext->annotation, "aether_return");
    gen->extern_registry[idx].params = NULL;
    gen->extern_registry[idx].param_full = NULL;
    gen->extern_registry[idx].params_aether = NULL;
    gen->extern_registry[idx].params_retain = NULL;
    gen->extern_registry[idx].params_noescape = NULL;
    gen->extern_registry[idx].params_holds = NULL;

    if (ext->child_count > 0) {
        gen->extern_registry[idx].params = malloc(ext->child_count * sizeof(TypeKind));
        /* Param annotations are stored as a comma-separated set on
         * `param->annotation` so multiple stack on one slot
         * (`@aether @retain string`). Test for an individual tag
         * via substring match. The lazy-allocation pattern below
         * keeps the per-extern parallel arrays NULL in the common
         * (no-annotation) case. */
        int any_aether = 0, any_retain = 0, any_noescape = 0, any_holds = 0;
        for (int i = 0; i < ext->child_count; i++) {
            ASTNode* param = ext->children[i];
            if (!param || !param->annotation) continue;
            if (strstr(param->annotation, "aether_param")) any_aether = 1;
            if (strstr(param->annotation, "retain_param")) any_retain = 1;
            if (strstr(param->annotation, "noescape_param")) any_noescape = 1;
            if (strstr(param->annotation, "into_param") ||
                strstr(param->annotation, "keep_param")) any_holds = 1;
        }
        if (any_aether) {
            gen->extern_registry[idx].params_aether =
                calloc(ext->child_count, sizeof(int));
        }
        if (any_retain) {
            gen->extern_registry[idx].params_retain =
                calloc(ext->child_count, sizeof(int));
        }
        if (any_noescape) {
            gen->extern_registry[idx].params_noescape =
                calloc(ext->child_count, sizeof(int));
        }
        if (any_holds) {
            gen->extern_registry[idx].params_holds =
                calloc(ext->child_count, sizeof(int));
        }
        gen->extern_registry[idx].param_full =
            calloc(ext->child_count, sizeof(Type*));
        for (int i = 0; i < ext->child_count; i++) {
            ASTNode* param = ext->children[i];
            if (param && param->node_type) {
                gen->extern_registry[idx].params[i] = param->node_type->kind;
                if (gen->extern_registry[idx].param_full) {
                    gen->extern_registry[idx].param_full[i] = param->node_type;
                }
            } else {
                gen->extern_registry[idx].params[i] = TYPE_UNKNOWN;
            }
            if (param && param->annotation) {
                if (gen->extern_registry[idx].params_aether &&
                    strstr(param->annotation, "aether_param")) {
                    gen->extern_registry[idx].params_aether[i] = 1;
                }
                if (gen->extern_registry[idx].params_retain &&
                    strstr(param->annotation, "retain_param")) {
                    gen->extern_registry[idx].params_retain[i] = 1;
                }
                if (gen->extern_registry[idx].params_noescape &&
                    strstr(param->annotation, "noescape_param")) {
                    gen->extern_registry[idx].params_noescape[i] = 1;
                }
                if (gen->extern_registry[idx].params_holds &&
                    (strstr(param->annotation, "into_param") ||
                     strstr(param->annotation, "keep_param"))) {
                    gen->extern_registry[idx].params_holds[i] = 1;
                }
            }
        }
    }
}

// Check if a function name is registered as a builder function. The
// registry holds module-qualified names with dots as underscores.
int is_builder_func_reg(CodeGenerator* gen, const char* func_name) {
    if (!gen || !func_name) return 0;
    const char* normalized = codegen_normalise_callee(func_name);
    for (int i = 0; i < gen->builder_func_reg_count; i++) {
        if (gen->builder_funcs_reg[i].name && strcmp(gen->builder_funcs_reg[i].name, normalized) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Find a user-fn definition by name in the program AST. Helper for
 * the bare-fn-adapter discovery pre-pass. */
static ASTNode* find_user_function_by_name(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->program || !name) return NULL;
    ASTNode* direct = find_function_definition_by_name(gen->program, name);
    if (direct) return direct;
    /* #940: a qualified call `mod.fn(...)` keeps its dotted name on the AST,
     * but the merged definition is `<namespace>_fn` — where the namespace is
     * the LAST segment of the module path (module_get_namespace's rule:
     * `std.foo.bar.fn` → namespace `bar` → `bar_fn`). Reconstruct that
     * merged form and retry, so cross-module callees resolve here. Without
     * it the bare-fn-arg discovery below never finds the callee, the
     * fn-typed param is never inspected, and the env-ignoring adapter for a
     * bare function passed across the import boundary is never emitted
     * (`_aether_bare_adapter_<name>' undeclared` in the caller's TU). */
    const char* last_dot = strrchr(name, '.');
    if (last_dot && last_dot != name) {
        const char* fn = last_dot + 1;
        /* Namespace = last path segment before the function name. */
        const char* ns_start = name;
        for (const char* p = name; p < last_dot; p++) {
            if (*p == '.') ns_start = p + 1;
        }
        size_t ns_len = (size_t)(last_dot - ns_start);
        if (ns_len > 0) {
            const char* merged = cg_internf("%.*s_%s", (int)ns_len, ns_start, fn);
            return find_function_definition_by_name(gen->program, merged);
        }
    }
    return NULL;
}

/* Pre-walk the AST registering bare-fn adapters for every coercion site
 * where a bare named function is wrapped as `(_AeClosure){.fn=name,
 * .env=NULL}`. This mirrors the registration that happens lazily at
 * the wrap-site codegen — doing it eagerly lets emit_bare_fn_adapters
 * run before main is emitted, so adapter forward declarations are
 * visible to user code that calls through them.
 *
 * The mirror is conservative: we register any bare-fn identifier
 * appearing as a call argument where the callee has a `fn`-typed
 * param, or in an `_aether_box_closure(...)` wrap position
 * (which the call-site arg coercion also handles). False positives
 * are harmless — they just emit an unused adapter the C compiler
 * inlines / discards. */
static void discover_bare_fn_adapters_walk(CodeGenerator* gen, ASTNode* node) {
    if (!gen || !node) return;
    /* AST_FUNCTION_CALL: register any bare-fn arg whose callee param
     * is `fn`-typed. */
    if (node->type == AST_FUNCTION_CALL && node->value && gen->program) {
        /* box_closure is a builtin, so it never resolves as a user
         * function below; register its bare-fn argument here or the
         * adapter the wrap site emits is never declared. */
        if (strcmp(node->value, "box_closure") == 0 && node->child_count == 1) {
            ASTNode* arg = node->children[0];
            if (arg && arg->type == AST_IDENTIFIER && arg->value &&
                find_user_function_by_name(gen, arg->value)) {
                register_bare_fn_adapter(gen, arg->value);
            }
        }
        ASTNode* callee = find_user_function_by_name(gen, node->value);
        if (callee) {
            int pi = 0;
            for (int j = 0; j < callee->child_count; j++) {
                ASTNode* p = callee->children[j];
                if (!p || p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK) continue;
                /* Map param index to call-arg index. Skip _ctx
                 * auto-injection — the user's child index 0 maps to
                 * the callee's first non-_ctx param. */
                if (p->node_type && p->node_type->kind == TYPE_FUNCTION &&
                    !p->node_type->is_fnptr &&
                    pi < node->child_count) {
                    ASTNode* arg = node->children[pi];
                    if (arg && arg->type == AST_IDENTIFIER && arg->value) {
                        if (find_user_function_by_name(gen, arg->value)) {
                            register_bare_fn_adapter(gen, arg->value);
                        }
                    }
                }
                pi++;
            }
        } else {
            /* #3038: an extern's `fn` parameter, a binary import's stub
             * among them, takes a named function through its adapter as an
             * Aether function's does. Registered only at the wrap site, the
             * adapter came after the code that called it: `undeclared`. */
            const char* ext = extern_name_for_call(gen, node->value);
            for (int ai = 0; ext && ai < node->child_count; ai++) {
                Type* pt = lookup_extern_param_type(gen, ext, ai);
                ASTNode* arg = node->children[ai];
                if (pt && pt->kind == TYPE_FUNCTION && !pt->is_fnptr && arg &&
                    arg->type == AST_IDENTIFIER && arg->value &&
                    find_user_function_by_name(gen, arg->value))
                    register_bare_fn_adapter(gen, arg->value);
            }
        }
    }
    /* #2055: an identifier the typechecker marked as a function value. */
    if (node->type == AST_IDENTIFIER && node->value && node->annotation &&
        strcmp(node->annotation, "fn_value") == 0 &&
        find_user_function_by_name(gen, node->value)) {
        register_bare_fn_adapter(gen, node->value);
    }
    /* A bare function stored into a `ptr` slot (a field store, a struct
     * literal's or a message's field, a global) is its code address, not a
     * box, so it needs no adapter there (#2890, emit_closure_into_ptr). */
    for (int i = 0; i < node->child_count; i++) {
        discover_bare_fn_adapters_walk(gen, node->children[i]);
    }
}

void discover_bare_fn_adapters(CodeGenerator* gen) {
    if (!gen || !gen->program) return;
    discover_bare_fn_adapters_walk(gen, gen->program);
}

/* Register `bare_fn_name` as needing an env-ignoring adapter emitted at
 * file finalisation. Returns 1 if newly added, 0 if it was already
 * registered. Idempotent / deduping — multiple wrap sites for the same
 * bare fn share one adapter. */
int register_bare_fn_adapter(CodeGenerator* gen, const char* bare_fn_name) {
    if (!gen || !bare_fn_name) return 0;
    for (int i = 0; i < gen->bare_fn_adapter_count; i++) {
        if (strcmp(gen->bare_fn_adapter_names[i], bare_fn_name) == 0) return 0;
    }
    if (gen->bare_fn_adapter_count >= gen->bare_fn_adapter_capacity) {
        int new_cap = gen->bare_fn_adapter_capacity ? gen->bare_fn_adapter_capacity * 2 : 8;
        char** nn = realloc(gen->bare_fn_adapter_names, sizeof(char*) * new_cap);
        if (!nn) return 0;
        gen->bare_fn_adapter_names = nn;
        gen->bare_fn_adapter_capacity = new_cap;
    }
    gen->bare_fn_adapter_names[gen->bare_fn_adapter_count++] = strdup(bare_fn_name);
    return 1;
}

/* Resolve a registered bare-fn name to its definition and emit the adapter
 * signature `static R _aether_bare_adapter_<name>(void* _ae_env, P0 _a0, ...)`.
 * Returns the resolved fdef (and fills param_count/ret_c) so the
 * caller can either terminate with `;` (forward decl) or `{ ... }` (body).
 * Returns NULL when the bare fn can't be resolved (caller skips it). */
static ASTNode* emit_bare_fn_adapter_signature(CodeGenerator* gen,
                                               const char* fname,
                                               int* param_count,
                                               const char** ret_c_out) {
    ASTNode* fdef = NULL;
    for (int j = 0; j < gen->program->child_count; j++) {
        ASTNode* c = gen->program->children[j];
        if (c && (c->type == AST_FUNCTION_DEFINITION ||
                  c->type == AST_BUILDER_FUNCTION) &&
            c->value && strcmp(c->value, fname) == 0) {
            fdef = c;
            break;
        }
    }
    if (!fdef) return NULL;
    /* The parameters and result as the function's prototype spells them,
     * a clause set's decided over its clauses (#2644, #2645): every one
     * (#3574), as 16 slots cut the adapter of a wider function, which then
     * forwarded too few arguments. */
    int pc = fn_param_count(fdef);
    *param_count = pc;
    Type* rt = fn_result_type(gen, fdef);
    const char* ret_c = rt ? get_c_type(rt) : "void";
    *ret_c_out = ret_c;
    fprintf(gen->output, "static AETHER_MAYBE_UNUSED %s _aether_bare_adapter_%s(void* _ae_env",
            ret_c, fname);
    for (int k = 0; k < pc; k++) {
        Type* pt = fn_param_type_at(gen, fdef, k);
        fprintf(gen->output, ", %s _ae_a%d", pt ? get_c_type(pt) : "int", k);
    }
    fprintf(gen->output, ")");
    return fdef;
}

/* #2586: named functions used as values (a bare name that is not a call),
 * found by a walk over the whole program before anything is classified or
 * emitted.
 *
 * A function pointer typed `fn(...) -> string` may point at an Aether
 * function or at C, and a call through it cannot tell which, nor which
 * return of an Aether function ran. Since 0.792 a `string` function
 * returning a field returns a copy of its own, so taking every result as
 * borrowed leaked one string per call (ae3d's component getters, called as
 * `setter(dst, getter(src))`), while taking every result as owned frees a
 * string C keeps (strerror's static buffer). So the call decides at run
 * time: a function used as a value that hands over owned strings marks the
 * one it returns (aether_fnptr_give, at its uniform-heap returns), and the
 * call takes its result as owned when it is the marked pointer, copying
 * anything else (aether_fnptr_take). A C function never marks, whatever
 * way its pointer arrived (cast from a raw `ptr`, an extern's result, a
 * field of C memory, an extern named as a value), and a function handed to
 * C is the function itself.
 *
 * The arguments follow the closure convention, slot by slot: a call through
 * such a pointer frees an owned string argument after the call, and a
 * parameter passed on through one is not kept by passing it, when no
 * function used as a value keeps what it receives at that slot (a named
 * function keeps a `string` parameter only through a reference of its own,
 * unless it stores it where nothing releases it; a `ptr` one, which a
 * string can reach, is kept by any escape). A parameter returned as it came
 * is no keep there: the call copies an unmarked result before it frees its
 * arguments. A C function behind the pointer takes its `string` arguments
 * as an extern's are taken, borrowed. */
static char** g_fnval_names = NULL;
static int g_fnval_count = 0;
static int g_fnval_cap = 0;

static void fnval_add(const char* name) {
    for (int i = 0; i < g_fnval_count; i++)
        if (strcmp(g_fnval_names[i], name) == 0) return;
    if (g_fnval_count == g_fnval_cap) {
        g_fnval_cap = g_fnval_cap ? g_fnval_cap * 2 : 16;
        g_fnval_names = (char**)aether_xrealloc(g_fnval_names, sizeof(char*) * (size_t)g_fnval_cap);
    }
    g_fnval_names[g_fnval_count++] = strdup(name);
}

/* The parameters in scope during the walk: a function's or a closure's
 * parameter shadows a function of its name in that body (std.mem's
 * `steady_growth(round: fn, ...)` names no user function `round`). */
/* Every one in scope, however deep (#3574): 256 slots left the rest
 * unrecorded, and a parameter past them did not shadow its function. */
static const char** g_fnval_shadow = NULL;
static int g_fnval_shadow_count = 0;
static int g_fnval_shadow_cap = 0;

static int fnval_shadowed(const char* name) {
    for (int i = g_fnval_shadow_count - 1; i >= 0; i--)
        if (strcmp(g_fnval_shadow[i], name) == 0) return 1;
    return 0;
}

/* A name in value position that names a function, and no parameter in
 * scope. A local spelt like a function is still taken: whether it is in
 * scope at the use is the checker's to say, and taking a function that is
 * not a value only costs it a mark and the argument slots it keeps. */
static void discover_fn_values_walk(CodeGenerator* gen, ASTNode* n) {
    if (!n) return;
    if (n->type == AST_IDENTIFIER && n->value && !fnval_shadowed(n->value)) {
        ASTNode* fd = find_function_definition_by_name(gen->program, n->value);
        if (fd && fd->type == AST_FUNCTION_DEFINITION) fnval_add(n->value);
    }
    int pushed = 0;
    if (n->type == AST_FUNCTION_DEFINITION || n->type == AST_BUILDER_FUNCTION ||
        n->type == AST_CLOSURE) {
        for (int i = 0; i < n->child_count; i++) {
            ASTNode* p = n->children[i];
            if (p && p->value &&
                (p->type == AST_PATTERN_VARIABLE || p->type == AST_CLOSURE_PARAM ||
                 (p->type == AST_VARIABLE_DECLARATION && n->type != AST_CLOSURE))) {
                if (g_fnval_shadow_count == g_fnval_shadow_cap) {
                    g_fnval_shadow_cap = g_fnval_shadow_cap ? g_fnval_shadow_cap * 2 : 64;
                    g_fnval_shadow = (const char**)aether_xrealloc(
                        (void*)g_fnval_shadow, sizeof(char*) * (size_t)g_fnval_shadow_cap);
                }
                g_fnval_shadow[g_fnval_shadow_count++] = p->value;
                pushed++;
            }
        }
    }
    for (int i = 0; i < n->child_count; i++) discover_fn_values_walk(gen, n->children[i]);
    g_fnval_shadow_count -= pushed;
}

void discover_fn_values(CodeGenerator* gen) {
    for (int i = 0; i < g_fnval_count; i++) free(g_fnval_names[i]);
    g_fnval_count = 0;
    g_fnval_shadow_count = 0;
    if (!gen || !gen->program) return;
    discover_fn_values_walk(gen, gen->program);
}

/* Is `name` a function used as a typed fn-pointer value (discover_fn_values)? */
int fn_value_name(const char* name) {
    if (!name) return 0;
    for (int i = 0; i < g_fnval_count; i++)
        if (strcmp(g_fnval_names[i], name) == 0) return 1;
    return 0;
}

/* #943: emit FORWARD DECLARATIONS for every registered bare-fn adapter.
 * Closure bodies (emitted before emit_bare_fn_adapters) may reference an
 * adapter, so its prototype must be in scope by then — otherwise the closure
 * function sees `_aether_bare_adapter_<name>' undeclared'. Emitted right
 * before the closure definitions; the full bodies still come later. */
void emit_bare_fn_adapter_decls(CodeGenerator* gen) {
    if (!gen || gen->bare_fn_adapter_count == 0 || !gen->program) return;
    print_line(gen, "// Bare-fn adapter forward declarations (closures may call them)");
    for (int i = 0; i < gen->bare_fn_adapter_count; i++) {
        int param_count = 0;
        const char* ret_c = "void";
        if (emit_bare_fn_adapter_signature(gen, gen->bare_fn_adapter_names[i], &param_count,
                                           &ret_c)) {
            fprintf(gen->output, ";\n");
        }
    }
    gen->bare_fn_adapter_declared = gen->bare_fn_adapter_count;
}

/* Emit `_aether_bare_adapter_<name>(void* env, args) -> R` for every
 * registered bare-fn name. The adapter ignores env and forwards to the
 * bare fn with its real C signature. Looks up each bare fn in the
 * program AST to derive its param + return type list; for fns that
 * can't be resolved (shouldn't happen — registration only fires from
 * the bare-fn coercion path which already confirms the def exists),
 * a no-op stub is emitted so the codegen isn't blocked. Must be called
 * AFTER all user fn forward decls and bodies — the adapter calls into
 * the bare fn by its real C name. */
void emit_bare_fn_adapters(CodeGenerator* gen) {
    if (!gen || gen->bare_fn_adapter_count == 0) return;
    if (!gen->program) return;
    print_line(gen, "// Bare-fn → fn-typed-slot env-ignoring adapters (ASK 3)");
    for (int i = 0; i < gen->bare_fn_adapter_count; i++) {
        const char* fname = gen->bare_fn_adapter_names[i];
        int param_count = 0;
        const char* ret_c = "void";
        ASTNode* fdef = emit_bare_fn_adapter_signature(gen, fname, &param_count, &ret_c);
        if (!fdef) continue;  /* Shouldn't happen; registration gate
                               * already confirmed existence. */
        Type* rt = fn_result_type(gen, fdef);
        /* A string result is handed over owned, as a closure's is (#2054):
         * the caller of a fn value cannot tell which return sites of the
         * function behind it are heap, so it frees every string result.
         * Wrapped the way the function's own callers see it -- passed
         * through when the function returns owned strings, copied when it
         * returns a literal or a borrow. */
        int owned_string = rt && rt->kind == TYPE_STRING;
        fprintf(gen->output, " {\n    (void)_ae_env;\n    ");
        if (rt) fprintf(gen->output, "return ");
        if (owned_string) fprintf(gen->output, "aether_uniform_heap_str((const char*)(");
        /* A @c_callback function is its bound symbol (#2664). */
        ASTNode* cb_def = fn_c_callback_def(gen, fdef);
        fprintf(gen->output, "%s(", cb_def ? c_callback_symbol(cb_def) : safe_c_name(fname));
        /* #2499: a closure call borrows its arguments. A `string` the
         * function keeps is its own reference, taken by its body (each
         * clause's, #2644) on entry (fn_def_string_param_captures), so the
         * adapter passes the caller's argument as it is. */
        for (int k = 0; k < param_count; k++) {
            if (k > 0) fprintf(gen->output, ", ");
            fprintf(gen->output, "_ae_a%d", k);
        }
        fprintf(gen->output, ")");
        if (owned_string) {
            fprintf(gen->output, "), %d)", function_def_returns_heap_string(gen, fdef) ? 1 : 0);
        }
        fprintf(gen->output, ";\n}\n");
    }
}

// Get the factory function for a builder function (default: "map_new").
const char* get_builder_factory(CodeGenerator* gen, const char* func_name) {
    if (!gen || !func_name) return "map_new";
    const char* normalized = codegen_normalise_callee(func_name);
    for (int i = 0; i < gen->builder_func_reg_count; i++) {
        if (gen->builder_funcs_reg[i].name && strcmp(gen->builder_funcs_reg[i].name, normalized) == 0) {
            return gen->builder_funcs_reg[i].factory ? gen->builder_funcs_reg[i].factory : "map_new";
        }
    }
    return "map_new";
}

// Look up a registry entry by name, trying both the exact form and
// the dot-normalised form. Module-qualified call sites store the
// function name with a dot (e.g. "http.response_set_body_n"), but
// externs are registered under the raw extern name (e.g.
// "http_response_set_body_n"). Without the second pass, a call
// reaching an extern via `import std.http` is not recognised as an
// extern call, and the codegen skips behaviours gated on
// is_extern_func — most importantly the #297 auto-unwrap of
// `string`-typed args. Inline `extern` declarations in the same
// .ae file matched fine because the call site's name and the
// registered name are identical.
/* #3546: by the registry's index, one probe a name, where a walk of the
 * whole registry for each of the several lookups a call makes (is it an
 * extern, its C name, each parameter's kind) made writing a program's
 * extern calls grow with its externs times its calls. */
static int find_extern_registry_index(CodeGenerator* gen, const char* func_name) {
    if (!gen || !func_name) return -1;
    intptr_t at = (intptr_t)strmap_get(&gen->extern_registry_index, func_name);
    if (at > 0) return (int)at - 1;
    /* Try the dot-normalised form: "ns.fn" → "ns_fn", whole however
     * long the name (#2539). */
    if (strchr(func_name, '.')) {
        at = (intptr_t)strmap_get(&gen->extern_registry_index, codegen_normalise_callee(func_name));
        if (at > 0) return (int)at - 1;
    }
    return -1;
}

// Check if a function name is registered as an extern function.
int is_extern_func(CodeGenerator* gen, const char* func_name) {
    return find_extern_registry_index(gen, func_name) >= 0;
}

// If `func_name` was declared via @extern("c_symbol"), return the C
// symbol bound to it. Otherwise returns `func_name` unchanged. Used
// at call sites: codegen translates the Aether-side name (which lives
// in the module namespace) into the actual C symbol the linker wants.
// See #234.
const char* lookup_extern_c_name(CodeGenerator* gen, const char* func_name) {
    if (!gen || !func_name) return func_name;
    int idx = find_extern_registry_index(gen, func_name);
    if (idx >= 0 && gen->extern_registry[idx].c_name) {
        return gen->extern_registry[idx].c_name;
    }
    return func_name;
}

/* The extern table's name for the extern a call to `func_name` reaches, or
 * NULL: the name itself (whole or dot-normalised), else, for `mod.f` where
 * `mod_f` is no Aether function of the program, the `f` after the dot, as
 * call_c_name resolves the call's C symbol. A call's parameter lookups key
 * on this, never on the C symbol: an `@extern("sym")` binding is filed under
 * its Aether name, and several bindings may share one symbol with different
 * parameters (#2915). */
const char* extern_name_for_call(CodeGenerator* gen, const char* func_name) {
    if (!gen || !func_name) return NULL;
    int idx = find_extern_registry_index(gen, func_name);
    const char* qdot = strchr(func_name, '.');
    if (idx < 0 && qdot && qdot[1] &&
        !(gen->program && find_function_definition_by_name(
              gen->program, codegen_normalise_callee(safe_c_name(func_name))))) {
        idx = find_extern_registry_index(gen, qdot + 1);
    }
    return idx >= 0 ? gen->extern_registry[idx].name : NULL;
}

// Look up the expected TypeKind for the nth parameter of an extern function.
// Returns TYPE_UNKNOWN if the function or parameter is not found.
TypeKind lookup_extern_param_kind(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return TYPE_UNKNOWN;
    if (param_idx < gen->extern_registry[idx].param_count && gen->extern_registry[idx].params) {
        return gen->extern_registry[idx].params[param_idx];
    }
    return TYPE_UNKNOWN;
}

// Full Type* sibling of the above (#1033) — NULL when unregistered or
// the param carried no node_type. Borrowed from the extern's AST.
Type* lookup_extern_param_type(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return NULL;
    if (param_idx >= 0 && param_idx < gen->extern_registry[idx].param_count &&
        gen->extern_registry[idx].param_full) {
        return gen->extern_registry[idx].param_full[param_idx];
    }
    return NULL;
}

Type* lookup_extern_return_type(CodeGenerator* gen, const char* func_name) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return NULL;
    return gen->extern_registry[idx].ret_type;
}

/* #4158: was extern `func_name` declared `-> T[] @aether`, so its C
 * function returns the AetherSlice itself? */
int is_aether_extern_return(CodeGenerator* gen, const char* func_name) {
    int idx = find_extern_registry_index(gen, func_name);
    return idx >= 0 && gen->extern_registry[idx].ret_aether;
}

// Returns 1 if the nth parameter of `func_name` was declared with the
// `@aether` annotation (`name: @aether string`), 0 otherwise. Used by
// call-site codegen to suppress the aether_string_data() unwrap on
// that arg slot — receiver is Aether-emitted C and dispatches on the
// AetherString magic via str_len; passing the unwrapped data pointer
// would strlen-truncate binary content at embedded NULs. See #351.
int is_aether_extern_param(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return 0;
    if (!gen->extern_registry[idx].params_aether) return 0;
    if (param_idx < 0 || param_idx >= gen->extern_registry[idx].param_count) return 0;
    return gen->extern_registry[idx].params_aether[param_idx];
}

/* Is argument `arg_idx` of a call to extern `func_name` one of its C
 * varargs: past the declared parameters of an extern declared with a
 * trailing `...` (#2914)? */
int is_extern_vararg_position(CodeGenerator* gen, const char* func_name, int arg_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    return idx >= 0 && gen->extern_registry[idx].is_variadic &&
           arg_idx >= gen->extern_registry[idx].param_count;
}

/* #3951: does a C header declare extern `func_name` (a libc name or
 * `@c_import`), so that its parameters have the header's C types? */
int extern_header_owns_prototype(CodeGenerator* gen, const char* func_name) {
    int idx = find_extern_registry_index(gen, func_name);
    return idx >= 0 && gen->extern_registry[idx].header_owned;
}

/* Is argument `arg_idx` of a call to `func_name` in a C-variadic `...`:
 * an extern's past its declared parameters (#2914), or an Aether
 * function's declared `f(fixed..., ...)` past its named ones? The type is
 * erased there, so whatever reads it, `va_arg` or a forwarded `va_list`
 * (#1244), reads it as C does (R4). */
int is_vararg_call_position(CodeGenerator* gen, const char* func_name, int arg_idx) {
    const char* ext = extern_name_for_call(gen, func_name);
    if (ext) return is_extern_vararg_position(gen, ext, arg_idx);
    if (!gen->program || !func_name) return 0;
    ASTNode* fdef = find_function_definition_by_name(gen->program, func_name);
    if (!fdef) fdef = find_function_definition_by_name(gen->program, codegen_normalise_callee(func_name));
    return fdef && annotation_has_marker(fdef->annotation, "varargs") &&
           arg_idx >= fn_param_count(fdef);
}

/* Returns 1 if extern `func_name`'s parameter at `param_idx` was
 * declared with `@retain`: the function keeps the pointer beyond
 * the call, so the call hands it a reference of its own (R4).
 * See codegen_func.c::register_extern_func and
 * the parser's @retain handling. Returns 0 if the function
 * isn't a registered extern, has no annotation, or the index
 * is out of range. */
int is_retain_extern_param(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return 0;
    if (!gen->extern_registry[idx].params_retain) return 0;
    if (param_idx < 0 || param_idx >= gen->extern_registry[idx].param_count) return 0;
    return gen->extern_registry[idx].params_retain[param_idx];
}

/* #2523: was extern `func_name`'s parameter at `param_idx` declared
 * `@noescape`, so the function uses the argument only during the call and
 * neither stores nor frees it? A closure passed there is the caller's to
 * release once the call returns, and a `ptr` slot takes a box on the
 * caller's stack. 0 for an unregistered extern, no annotation or an index
 * out of range: the conservative answer, under which the callee keeps it. */
int is_noescape_extern_param(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return 0;
    if (!gen->extern_registry[idx].params_noescape) return 0;
    if (param_idx < 0 || param_idx >= gen->extern_registry[idx].param_count) return 0;
    return gen->extern_registry[idx].params_noescape[param_idx];
}

/* Was extern `func_name`'s parameter at `param_idx` declared `@into` (the
 * call's result holds the argument past the call, #2990) or `@keep` (a
 * binary import's stub for an Aether function that keeps it, #3013)? A
 * closure passed there is given a heap box with a reference of its own, as
 * for `@retain`. */
int is_holding_extern_param(CodeGenerator* gen, const char* func_name, int param_idx) {
    int idx = find_extern_registry_index(gen, func_name);
    if (idx < 0) return 0;
    if (!gen->extern_registry[idx].params_holds) return 0;
    if (param_idx < 0 || param_idx >= gen->extern_registry[idx].param_count) return 0;
    return gen->extern_registry[idx].params_holds[param_idx];
}

// Check if an AST subtree contains a return statement with a value.
// Stops at AST_CLOSURE boundaries: a nested lambda's `return` belongs
// to that lambda, not to the enclosing function/closure. Without this
// stop, `|| { inner = |x| { return x*2 }; call(inner, 3) }` would have
// its outer closure mis-typed as returning-int (picking up inner's
// `return`) when the outer actually has no return statement of its own.
// A call's trailing block is no such boundary: it runs inline, and its
// `return` is the enclosing function's (#2766).
int has_return_value(ASTNode* node) {
    if (!node) return 0;
    if (ast_is_own_function(node)) return 0;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 0 && node->children[0]) {
        // Print statements don't count as "return values" - they're void
        if (node->children[0]->type == AST_PRINT_STATEMENT) {
            return 0;
        }
        return 1;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (has_return_value(node->children[i])) return 1;
    }
    return 0;
}

// Names that are unconditionally declared by the C standard library
// (or POSIX headers we already include via the prelude) and whose
// signatures we don't want to redeclare from the user's `extern`. The
// generated C already pulls in <stdlib.h>/<stdio.h>/<string.h>/<unistd.h>,
// so a redeclaration of `sleep` / `exit` / `printf` / etc. with the
// Aether-translated prototype would conflict whenever the libc and
// Aether parameter shapes differ (e.g. unsigned vs int sleep, varargs
// vs typed printf). The user's `extern foo(...)` is still useful — it
// registers the function for type-aware call-site emission — but we
// skip writing the C forward declaration. Issue #233.
/* The C library functions whose declaration an `extern` of the same name
 * does not emit: the system header's prototype is the canonical one, and
 * Aether's spelling of it (`void sleep(int)` for libc's `unsigned int
 * sleep(unsigned int)`) would conflict. Skipping is sound only when that
 * header is in the translation unit, so each name maps to the header that
 * declares it, and emit_libc_extern_headers (codegen.c) includes it for
 * every skipped name a program declares; NULL is a header the prelude
 * always includes (stdio.h, stdlib.h, string.h, time.h). `extern
 * signal(...)` was skipped with no <signal.h> anywhere, and gcc 14 rejects
 * the implicit declaration (#2676). */
typedef struct { const char* name; const char* header; } LibcExtern;

static const LibcExtern libc_externs[] = {
    /* Process / signal */
    { "sleep", "unistd.h" }, { "usleep", "unistd.h" },
    { "exit", NULL }, { "_exit", "unistd.h" }, { "abort", NULL }, { "atexit", NULL },
    { "fork", "unistd.h" }, { "wait", "sys/wait.h" }, { "waitpid", "sys/wait.h" },
    { "execv", "unistd.h" }, { "execvp", "unistd.h" }, { "execve", "unistd.h" },
    { "getpid", "unistd.h" }, { "getppid", "unistd.h" }, { "getuid", "unistd.h" },
    { "geteuid", "unistd.h" }, { "getgid", "unistd.h" }, { "getegid", "unistd.h" },
    { "signal", "signal.h" }, { "kill", "signal.h" }, { "raise", "signal.h" },
    /* Standard I/O */
    { "printf", NULL }, { "fprintf", NULL }, { "sprintf", NULL }, { "snprintf", NULL },
    { "vprintf", NULL }, { "vfprintf", NULL }, { "vsprintf", NULL }, { "vsnprintf", NULL },
    { "puts", NULL }, { "fputs", NULL }, { "gets", NULL }, { "fgets", NULL },
    { "getc", NULL }, { "putc", NULL }, { "getchar", NULL }, { "putchar", NULL },
    { "ungetc", NULL }, { "fopen", NULL }, { "fclose", NULL }, { "fflush", NULL },
    { "freopen", NULL }, { "fread", NULL }, { "fwrite", NULL }, { "fseek", NULL },
    { "ftell", NULL }, { "rewind", NULL }, { "feof", NULL }, { "ferror", NULL },
    { "fileno", NULL }, { "perror", NULL }, { "clearerr", NULL }, { "rename", NULL },
    /* Memory */
    { "malloc", NULL }, { "calloc", NULL }, { "realloc", NULL }, { "free", NULL },
    /* String: strdup/strndup and the size_t-argument functions like
     * strstr/strchr clash on prototype shape too. */
    { "strlen", NULL }, { "strcmp", NULL }, { "strncmp", NULL }, { "strcpy", NULL },
    { "strncpy", NULL }, { "strcat", NULL }, { "strncat", NULL }, { "strdup", NULL },
    { "strndup", NULL }, { "strstr", NULL }, { "strchr", NULL }, { "strrchr", NULL },
    { "strpbrk", NULL }, { "strspn", NULL }, { "strcspn", NULL }, { "strtok", NULL },
    { "strtok_r", NULL }, { "strcasecmp", "strings.h" }, { "strncasecmp", "strings.h" },
    { "memcpy", NULL }, { "memset", NULL }, { "memmove", NULL }, { "memcmp", NULL },
    { "memchr", NULL },
    /* Number conversion */
    { "atoi", NULL }, { "atol", NULL }, { "atoll", NULL }, { "atof", NULL },
    { "strtol", NULL }, { "strtoul", NULL }, { "strtoll", NULL }, { "strtoull", NULL },
    { "strtod", NULL }, { "strtof", NULL }, { "abs", NULL }, { "labs", NULL },
    { "llabs", NULL },
    /* Sort / search: fn-pointer parameters clash with Aether's `ptr`
     * lowering to `void*`. */
    { "qsort", NULL }, { "qsort_r", NULL }, { "bsearch", NULL },
    /* Environment */
    { "getenv", NULL }, { "setenv", NULL }, { "putenv", NULL }, { "unsetenv", NULL },
    /* POSIX file operations */
    { "open", "fcntl.h" }, { "close", "unistd.h" }, { "read", "unistd.h" },
    { "write", "unistd.h" }, { "lseek", "unistd.h" }, { "dup", "unistd.h" },
    { "dup2", "unistd.h" }, { "pipe", "unistd.h" }, { "access", "unistd.h" },
    { "isatty", "unistd.h" }, { "unlink", "unistd.h" }, { "rmdir", "unistd.h" },
    { "mkdir", "sys/stat.h" }, { "stat", "sys/stat.h" }, { "fstat", "sys/stat.h" },
    { "lstat", "sys/stat.h" },
    /* Time */
    { "time", NULL }, { "clock", NULL }, { "clock_gettime", NULL },
    { "gettimeofday", "sys/time.h" }, { "localtime", NULL }, { "gmtime", NULL },
    { "mktime", NULL }, { "strftime", NULL },
    { NULL, NULL }
};

static const LibcExtern* libc_extern_find(const char* name) {
    if (!name) return NULL;
    for (int i = 0; libc_externs[i].name; i++) {
        if (strcmp(name, libc_externs[i].name) == 0) return &libc_externs[i];
    }
    return NULL;
}

static int extern_name_is_libc_conflict(const char* name) {
    return libc_extern_find(name) != NULL;
}

const char* libc_extern_header(const char* name) {
    const LibcExtern* e = libc_extern_find(name);
    return e ? e->header : NULL;
}

/* #2799: the header of cl.exe's C library that declares, under its POSIX
 * name, a function the table above finds in <unistd.h>, which MSVC does not
 * have: getpid and isatty were undeclared (C4013). NULL for a name MSVC does
 * not provide, or whose header the table already names. */
const char* libc_extern_msvc_header(const char* name) {
    static const LibcExtern msvc[] = {
        { "getpid", "process.h" }, { "_exit", "process.h" }, { "execv", "process.h" },
        { "execvp", "process.h" }, { "execve", "process.h" },
        { "close", "io.h" }, { "read", "io.h" }, { "write", "io.h" }, { "lseek", "io.h" },
        { "dup", "io.h" }, { "dup2", "io.h" }, { "access", "io.h" }, { "isatty", "io.h" },
        { "unlink", "io.h" }, { "rmdir", "direct.h" },
        { NULL, NULL }
    };
    for (int i = 0; name && msvc[i].name; i++)
        if (strcmp(name, msvc[i].name) == 0) return msvc[i].header;
    return NULL;
}

// Generate extern C function declaration
// extern printf(format: string) -> int  =>  extern int printf(const char*);
void generate_extern_declaration(CodeGenerator* gen, ASTNode* ext) {
    if (!ext || ext->type != AST_EXTERN_FUNCTION) return;

    // Register parameter types for call-site type-aware casting
    register_extern_func(gen, ext);

    // Skip the C forward declaration for libc-conflicting names — the
    // libc headers we include in the prelude already declare them with
    // the canonical prototype. Without this skip, e.g. `extern sleep(ms:
    // int)` produces `void sleep(int);` which conflicts with libc's
    // `unsigned int sleep(unsigned int)` and breaks compilation.
    // The function's name is still registered above, so call-site code
    // generation uses the correct cast-to-libc-type emission.
    // @extern("c_symbol") aether_name(...) — the Aether-side name
    // (ext->value) lives in the module namespace, but the C forward
    // declaration and every call site use the annotated C symbol.
    // Closes #234.
    const char* c_name = ext->value;
    const char* c_sym = extern_c_symbol(ext);
    if (c_sym) {
        c_name = c_sym;
    }

    if (extern_name_is_libc_conflict(c_name)) {
        fprintf(gen->output,
                "// Extern C function: %s (libc-provided, declaration skipped)\n",
                c_name);
        return;
    }

    /* `@c_import` (#1239): a C header owns this prototype. Emitting our own
     * would put a second declaration in the TU whose spelling is only
     * ABI-compatible, not identical (int vs uint8_t, long vs size_t, void*
     * vs a typed pointer), the source of the LTO type-mismatch warnings.
     * Emitting nothing makes disagreement impossible, and the C compiler
     * still checks every call site against the header. Also the only shape
     * that is safe for a `static inline` helper (#1241), which has no
     * linkable symbol for a non-static prototype to refer to. The name is
     * registered above, so call-site casts are unaffected. */
    if (extern_is_c_import(ext)) {
        fprintf(gen->output,
                "// Extern C function: %s (@c_import, header owns the prototype)\n",
                c_name);
        return;
    }

    fprintf(gen->output, "// Extern C function: %s\n", c_name);

    // Generate return type (map Aether types to C types)
    if (ext->node_type && ext->node_type->kind != TYPE_VOID) {
        /* A C ABI alias / qualified type (`c_alias` set: `size_t`,
         * `const void*`, `char*`, ...) emits its exact C spelling so
         * the prototype matches the system header byte-for-byte. */
        if (ext->node_type->c_alias) {
            fprintf(gen->output, "%s", ext->node_type->c_alias);
        } else
        switch (ext->node_type->kind) {
            case TYPE_STRING:
                fprintf(gen->output, "const char*");
                break;
            case TYPE_FLOAT:
                fprintf(gen->output, "double");  // C uses double by default
                break;
            case TYPE_LONGDOUBLE:
                fprintf(gen->output, "long double");
                break;
            case TYPE_PTR:
                /* `*StructName` typed pointer (PR #307): TYPE_PTR with a
                 * TYPE_STRUCT element. Emit `StructName*` so the extern
                 * declaration matches the runtime header's signature
                 * exactly — otherwise downstream C compilers see
                 * conflicting prototypes (`void* foo(void*)` here vs
                 * `StructName* foo(StructName*)` in the runtime .h)
                 * and refuse to link. Bare `ptr` (no element type) stays
                 * `void*`. */
                if (ext->node_type->element_type &&
                    ext->node_type->element_type->kind == TYPE_STRUCT &&
                    ext->node_type->element_type->struct_name) {
                    const char* sname = ext->node_type->element_type->struct_name;
                    if (aether_is_c_import_struct(sname)) {
                        /* `@c_import` structs have no aetherc-emitted
                         * typedef; some headers (<time.h> `struct tm`)
                         * don't ship one either.  `struct Name*` is the
                         * portable form. */
                        fprintf(gen->output, "%s %s*", aether_c_tag(sname), sname);
                    } else {
                        fprintf(gen->output, "%s*", sname);
                    }
                } else {
                    fprintf(gen->output, "void*");
                }
                break;
            case TYPE_BOOL:
                fprintf(gen->output, "int");
                break;
            case TYPE_TUPLE:
                // `-> (T1, T2, ...)` — the C function returns a struct
                // by value with the matching `_tuple_T1_T2` shape. The
                // typedef was synthesised in codegen.c's pre-scan so
                // it's already in scope here. Issue #271.
                fprintf(gen->output, "%s", get_c_type(ext->node_type));
                break;
            case TYPE_ARRAY:
                /* #1286: a C function hands back a bare `T*`; the call
                 * site wraps it into an (unbounded) slice view.
                 * #4158: `-> T[] @aether` is the slice itself. */
                if (type_is_slice(ext->node_type) &&
                    annotation_has_marker(ext->annotation, "aether_return"))
                    fprintf(gen->output, "AetherSlice");
                else if (type_is_slice(ext->node_type) && ext->node_type->element_type)
                    fprintf(gen->output, "%s*", get_c_type(ext->node_type->element_type));
                else if (type_is_sized_array(ext->node_type))   /* #4258 */
                    fprintf(gen->output, "%s", c_result_type(ext->node_type));
                else
                    generate_type(gen, ext->node_type);
                break;
            default:
                generate_type(gen, ext->node_type);
                break;
        }
    } else {
        fprintf(gen->output, "void");
    }

    fprintf(gen->output, " %s(", c_name);  // No mangling: extern refers to actual C symbol

    // Generate parameters
    int first_param = 1;
    for (int i = 0; i < ext->child_count; i++) {
        ASTNode* param = ext->children[i];
        if (param->type == AST_IDENTIFIER) {
            if (!first_param) fprintf(gen->output, ", ");
            first_param = 0;

            // Map Aether types to C types
            if (param->node_type) {
                if (param->node_type->c_alias) {
                    /* C ABI alias / qualified type — exact C spelling. */
                    fprintf(gen->output, "%s", param->node_type->c_alias);
                } else
                switch (param->node_type->kind) {
                    case TYPE_STRING:
                        fprintf(gen->output, "const char*");
                        break;
                    case TYPE_FLOAT:
                        fprintf(gen->output, "double");
                        break;
                    case TYPE_LONGDOUBLE:
                        fprintf(gen->output, "long double");
                        break;
                    case TYPE_PTR:
                        /* See the matching note on the return-type switch
                         * above — typed `*StructName` parameters must
                         * emit `StructName*`, not `void*`. */
                        if (param->node_type->element_type &&
                            param->node_type->element_type->kind == TYPE_STRUCT &&
                            param->node_type->element_type->struct_name) {
                            const char* sname = param->node_type->element_type->struct_name;
                            if (aether_is_c_import_struct(sname)) {
                                fprintf(gen->output, "%s %s*", aether_c_tag(sname), sname);
                            } else {
                                fprintf(gen->output, "%s*", sname);
                            }
                        } else {
                            fprintf(gen->output, "void*");
                        }
                        break;
                    case TYPE_BOOL:
                        fprintf(gen->output, "int");
                        break;
                    case TYPE_TUPLE:
                        /* `v: (T1, T2, ...)` — by-value C struct parameter
                         * with the matching `_tuple_T1_T2` shape (#1033),
                         * the parameter-position mirror of the #271 tuple
                         * return. The typedef is synthesized in codegen.c's
                         * pre-scan, so it's already in scope here. */
                        fprintf(gen->output, "%s", get_c_type(param->node_type));
                        break;
                    case TYPE_ARRAY:
                        /* #1286: C sees `T*`; the call site passes `.ptr`.
                         * #4100: `@aether T[]` is the slice itself. */
                        if (type_is_slice(param->node_type) && param->annotation &&
                            strstr(param->annotation, "aether_param"))
                            fprintf(gen->output, "AetherSlice");
                        else if (type_is_slice(param->node_type) && param->node_type->element_type)
                            fprintf(gen->output, "%s*", get_c_type(param->node_type->element_type));
                        else
                            generate_type(gen, param->node_type);
                        break;
                    default:
                        generate_type(gen, param->node_type);
                        break;
                }
            } else {
                fprintf(gen->output, "int");
            }
        }
    }
    int is_varargs = extern_is_varargs(ext);
    if (first_param && !is_varargs) {
        fprintf(gen->output, "void");
    }

    // Variadic externs: append `, ...` to the C prototype.  The
    // varargs flag is set by the parser when the user writes
    // `extern foo(fmt: string, ...)` (annotation "varargs") or
    // `@extern("sym") foo(fmt: string, ...)` (annotation
    // "c_symbol:NAME;varargs").  Standalone `(...)` (no named params)
    // emits as `(...)`.
    if (is_varargs) {
        if (first_param) {
            fprintf(gen->output, "...");
        } else {
            fprintf(gen->output, ", ...");
        }
    }

    fprintf(gen->output, ");\n\n");
}

// Scan AST for multi-return statements and merge their tuple types
void merge_return_tuple_types(ASTNode* node, Type* merged) {
    if (!node || !merged) return;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 1 &&
        node->child_count == merged->tuple_count) {
        for (int i = 0; i < node->child_count; i++) {
            ASTNode* val = node->children[i];
            if (merged->tuple_types[i]->kind == TYPE_UNKNOWN && val->node_type &&
                val->node_type->kind != TYPE_UNKNOWN) {
                free_type(merged->tuple_types[i]);
                merged->tuple_types[i] = clone_type(val->node_type);
            }
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        merge_return_tuple_types(node->children[i], merged);
    }
}

/* The tuple result of one name (#2897): the type its calls take, the last
 * definition's in program order, and per position the type a variable
 * destructured from a call takes when it has none: the first definition's
 * that knows that position, else the last one's. A walk of the program per
 * definition gave exactly these, and made a set of n clauses that return a
 * tuple n walks of the program. */
typedef struct {
    Type* call_type;
    Type** var_types;
    char* var_known;
    int var_count;
} TupleResult;

static void tuple_result_add(StrMap* results, const char* name, Type* type) {
    TupleResult* r = strmap_get(results, name);
    if (!r) {
        r = calloc(1, sizeof(TupleResult));
        if (!r) { fprintf(stderr, "Fatal: out of memory typing tuple calls\n"); exit(1); }
        strmap_put(results, name, r);
    }
    r->call_type = type;
    if (type->tuple_count > r->var_count) {
        Type** vt = realloc(r->var_types, sizeof(Type*) * (size_t)type->tuple_count);
        char* vk = realloc(r->var_known, (size_t)type->tuple_count);
        if (!vt || !vk) { fprintf(stderr, "Fatal: out of memory typing tuple calls\n"); exit(1); }
        for (int i = r->var_count; i < type->tuple_count; i++) { vt[i] = NULL; vk[i] = 0; }
        r->var_types = vt;
        r->var_known = vk;
        r->var_count = type->tuple_count;
    }
    for (int i = 0; i < type->tuple_count; i++) {
        if (r->var_known[i]) continue;
        Type* t = type->tuple_types[i];
        r->var_types[i] = t;
        r->var_known[i] = t && t->kind != TYPE_UNKNOWN;
    }
}

static void propagate_tuple_results(ASTNode* node, StrMap* results) {
    if (!node) return;
    if (node->type == AST_FUNCTION_CALL && node->value) {
        TupleResult* r = strmap_get(results, node->value);
        if (r) {
            if (node->node_type) free_type(node->node_type);
            node->node_type = clone_type(r->call_type);
        }
    }
    // Also update tuple destructure variables whose RHS is such a call
    if (node->type == AST_TUPLE_DESTRUCTURE && node->child_count >= 2) {
        ASTNode* rhs = node->children[node->child_count - 1];
        TupleResult* r = (rhs && rhs->type == AST_FUNCTION_CALL && rhs->value)
                             ? strmap_get(results, rhs->value) : NULL;
        int var_count = node->child_count - 1;
        for (int i = 0; r && i < var_count && i < r->var_count; i++) {
            ASTNode* var = node->children[i];
            if (var && (!var->node_type || var->node_type->kind == TYPE_UNKNOWN)) {
                if (var->node_type) free_type(var->node_type);
                var->node_type = clone_type(r->var_types[i]);
            }
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        propagate_tuple_results(node->children[i], results);
    }
}

// Propagate each tuple-returning function's merged return type (a
// definition's, a builder's or an extern's) to all its call sites and to
// tuple destructuring variables, in one walk of the program.
void propagate_tuple_types_to_calls(ASTNode* program) {
    if (!program) return;
    StrMap results;
    strmap_init(&results);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child || !child->value || !child->node_type ||
            child->node_type->kind != TYPE_TUPLE) continue;
        if (child->type == AST_FUNCTION_DEFINITION || child->type == AST_BUILDER_FUNCTION ||
            child->type == AST_EXTERN_FUNCTION)
            tuple_result_add(&results, child->value, child->node_type);
    }
    if (strmap_count(&results) > 0) propagate_tuple_results(program, &results);
    for (int i = 0; i < strmap_count(&results); i++) {
        TupleResult* r = strmap_value_at(&results, i);
        if (!r) continue;
        free(r->var_types);
        free(r->var_known);
        free(r);
    }
    strmap_free(&results);
}

/* Inline bodies for the std.mem scalar accessors (#1733).
 *
 * Returns 1 if `func` is one of them and a body was emitted; 0 otherwise.
 *
 * Each entry is copied VERBATIM from std/mem/aether_mem.c, but for its GCC
 * builtins, spelled _AE_MEMCPY / _AE_CLZ32 / _AE_CLZ64 here: the builtins
 * under GCC and Clang, and memcpy and plain C under another compiler, which
 * has none of them (#2799; the prelude defines the three). The null returns
 * are deliberately asymmetric and must stay that way:
 *   - get_byte / get_byte_sz -> -1;  every other getter -> 0 / 0.0;
 *     every setter -> 0.
 * The integer getters DEREFERENCE (inheriting the platform alignment
 * requirement, exactly as today) while the float accessors go through
 * memcpy (unaligned-safe, exactly as today). Copying that distinction is
 * what makes "same as the extern" true rather than approximately true.
 *
 * get_ptr/set_ptr were first excluded as never hot; a ported VM showed
 * otherwise, and they are now lowered through memcpy (see their entries).
 *
 * The bodies reference the wrapper's own parameter names (p / i / offset /
 * value / bits), which are the names in std/mem/module.ae and are what this
 * emitter prints for the signature. Differential integration tests pin
 * this coupling, including the unchecked companions (#2379). */
typedef struct { const char* name; const char* body; } MemAccessorBody;

static const MemAccessorBody MEM_ACCESSOR_BODIES[] = {
    { "mem_get_byte",
      "    if (!p) return -1;\n"
      "    return (int)((unsigned char*)p)[i];\n" },
    { "mem_set_byte",
      "    if (!p) return 0;\n"
      "    ((unsigned char*)p)[i] = (unsigned char)value;\n"
      "    return 1;\n" },
    { "mem_get_byte_sz",
      "    if (!p) return -1;\n"
      "    return (int)((unsigned char*)p)[i];\n" },
    { "mem_set_byte_sz",
      "    if (!p) return 0;\n"
      "    ((unsigned char*)p)[i] = (unsigned char)value;\n"
      "    return 1;\n" },
    { "mem_get_int",
      "    if (!p) return 0;\n"
      "    return *(int32_t*)((char*)p + offset);\n" },
    { "mem_set_int",
      "    if (!p) return 0;\n"
      "    *(int32_t*)((char*)p + offset) = (int32_t)value;\n"
      "    return 1;\n" },
    { "mem_get_long",
      "    if (!p) return 0;\n"
      "    return *(int64_t*)((char*)p + offset);\n" },
    { "mem_set_long",
      "    if (!p) return 0;\n"
      "    *(int64_t*)((char*)p + offset) = value;\n"
      "    return 1;\n" },
    { "mem_get_float32",
      "    if (!p) return 0.0;\n"
      "    float _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return (double)_ae_g_v;\n" },
    { "mem_set_float32",
      "    if (!p) return 0;\n"
      "    float _ae_g_v = (float)value;\n"
      "    _AE_MEMCPY((char*)p + offset, &_ae_g_v, sizeof(_ae_g_v));\n"
      "    return 1;\n" },
    { "mem_get_float64",
      "    if (!p) return 0.0;\n"
      "    double _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return _ae_g_v;\n" },
    { "mem_set_float64",
      "    if (!p) return 0;\n"
      "    _AE_MEMCPY((char*)p + offset, &value, sizeof(value));\n"
      "    return 1;\n" },
    /* The rest were added when a profile of mquickjs-ae (a C engine ported
     * to Aether, whose VM reads its heap through std.mem) put about 30% of
     * its run time in calls to aether_mem_long_to_ptr / ptr_to_long alone,
     * with get_ptr and the narrow widths close behind. */
    { "mem_ptr_to_long",
      "    return (int64_t)(uintptr_t)p;\n" },
    { "mem_long_to_ptr",
      "    return (void*)(uintptr_t)addr;\n" },
    /* get_ptr/set_ptr go through memcpy rather than the extern's typed
     * `*(void**)` deref: the same result on the aligned slots their contract
     * requires, but alias-safe once inlined. Inlined typed pointer accesses
     * next to int64 accesses of the same heap slots let clang reorder them
     * (type-based alias analysis) and crashed mquickjs-ae's Octane run. */
    { "mem_get_ptr",
      "    if (!p) return NULL;\n"
      "    void* _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return _ae_g_v;\n" },
    { "mem_set_ptr",
      "    if (!p) return 0;\n"
      "    _AE_MEMCPY((char*)p + offset, &value, sizeof(value));\n"
      "    return 1;\n" },
    { "mem_get_int8",
      "    if (!p) return 0;\n"
      "    return (int)((int8_t*)p)[offset];\n" },
    { "mem_set_int8",
      "    if (!p) return 0;\n"
      "    ((int8_t*)p)[offset] = (int8_t)(value & 0xff);\n"
      "    return 1;\n" },
    { "mem_get_uint8",
      "    if (!p) return 0;\n"
      "    return (int)((uint8_t*)p)[offset];\n" },
    { "mem_set_uint8",
      "    if (!p) return 0;\n"
      "    ((uint8_t*)p)[offset] = (uint8_t)(value & 0xff);\n"
      "    return 1;\n" },
    { "mem_get_int16",
      "    if (!p) return 0;\n"
      "    int16_t _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return (int)_ae_g_v;\n" },
    { "mem_set_int16",
      "    if (!p) return 0;\n"
      "    int16_t _ae_g_v = (int16_t)(value & 0xffff);\n"
      "    _AE_MEMCPY((char*)p + offset, &_ae_g_v, sizeof(_ae_g_v));\n"
      "    return 1;\n" },
    { "mem_get_uint16",
      "    if (!p) return 0;\n"
      "    uint16_t _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return (int)_ae_g_v;\n" },
    { "mem_set_uint16",
      "    if (!p) return 0;\n"
      "    uint16_t _ae_g_v = (uint16_t)(value & 0xffff);\n"
      "    _AE_MEMCPY((char*)p + offset, &_ae_g_v, sizeof(_ae_g_v));\n"
      "    return 1;\n" },
    { "mem_get_uint32",
      "    if (!p) return 0;\n"
      "    uint32_t _ae_g_v;\n"
      "    _AE_MEMCPY(&_ae_g_v, (char*)p + offset, sizeof(_ae_g_v));\n"
      "    return (int64_t)_ae_g_v;\n" },
    { "mem_set_uint32",
      "    if (!p) return 0;\n"
      "    uint32_t _ae_g_v = (uint32_t)(value & 0xFFFFFFFF);\n"
      "    _AE_MEMCPY((char*)p + offset, &_ae_g_v, sizeof(_ae_g_v));\n"
      "    return 1;\n" },
    { "mem_bits_of_float",
      "    int64_t _ae_b; _AE_MEMCPY(&_ae_b, &value, sizeof(_ae_b)); return _ae_b;\n" },
    { "mem_float_from_bits",
      "    double _ae_d; _AE_MEMCPY(&_ae_d, &bits, sizeof(_ae_d)); return _ae_d;\n" },
    { "mem_clz32",
      "    return _AE_CLZ32((unsigned int)value);\n" },
    { "mem_clz64",
      "    return _AE_CLZ64((unsigned long long)value);\n" },
};

static int emit_mem_accessor_body(CodeGenerator* gen, ASTNode* func) {
    if (!func || !func->value) return 0;
    if (!fn_has_internal_linkage(func)) return 0;
    const char* cname = safe_c_name(func->value);
    if (!cname) return 0;

    for (size_t k = 0;
         k < sizeof(MEM_ACCESSOR_BODIES) / sizeof(MEM_ACCESSOR_BODIES[0]);
         k++) {
        const char* name = MEM_ACCESSOR_BODIES[k].name;
        const char* body = MEM_ACCESSOR_BODIES[k].body;
        if (strcmp(cname, name) != 0) {
            /* Only scalar loads/stores have unchecked companions. Reuse
             * the exact checked body after its leading null guard, keeping
             * widths, conversions and alias-safe memcpy paths in sync. */
            size_t n = strlen(name);
            if (strncmp(body, "    if (!p) return ", 19) != 0 ||
                strncmp(cname, name, n) != 0 ||
                strcmp(cname + n, "_unchecked") != 0) continue;
            body = strchr(body, '\n') + 1;
        }

        /* The canned bodies name the wrapper's parameters directly (p / i /
         * offset / value), which are the names in std/mem/module.ae and the
         * ones this emitter prints for the signature. That coupling is
         * pinned by tests/integration/mem_inline_accessors, which compares
         * every lowered accessor against its extern for equal results --
         * including the null paths -- so a rename in std.mem fails loudly
         * there rather than silently emitting C that will not compile. */
        fputs(body, gen->output);
        return 1;
    }
    return 0;
}

/* #2645: the type a function returns in C, decided once for every place
 * that spells it: the prototype, the definition and, for a function written
 * as several clauses, the dispatcher and each clause function. Its declared
 * type, else int when a body returns a value (the legacy default), else
 * void (#354). A clause set is decided over every clause: the first
 * declared type among them, else int when any clause returns a value. The
 * prototype read the first clause and the definition all of them, so a set
 * whose first clause returned nothing was declared void and defined int. */
Type* fn_result_type(CodeGenerator* gen, ASTNode* fn) {
    static Type int_type = { .kind = TYPE_INT };
    if (!fn) return NULL;
    const DefClauses* dc = gen ? fn_def_clause_set(gen->program, fn) : NULL;
    int n = dc ? dc->count : 1;
    int returns_value = 0;
    for (int c = 0; c < n; c++) {
        ASTNode* clause = dc ? dc->nodes[c] : fn;
        Type* t = clause->node_type;
        if (t && t->kind != TYPE_VOID && t->kind != TYPE_UNKNOWN) return t;
        if (!returns_value) returns_value = has_return_value(clause);
    }
    return returns_value ? &int_type : NULL;
}

void emit_fn_result_c_type(CodeGenerator* gen, ASTNode* fn) {
    Type* t = fn_result_type(gen, fn);
    if (t) fprintf(gen->output, "%s", c_result_type(t));
    else fprintf(gen->output, "void");
}

/* ast_is_param_node, by the C signature: a variable, a literal or struct
 * pattern (one C parameter each), a list pattern (a pointer and a length). */
static int is_param_node(const ASTNode* c) {
    return ast_is_param_node(c);
}

static int is_list_param_node(const ASTNode* c) {
    return c && (c->type == AST_PATTERN_LIST || c->type == AST_PATTERN_CONS);
}

int fn_param_count(ASTNode* fn) {
    int n = 0;
    for (int i = 0; fn && i < fn->child_count; i++)
        if (is_param_node(fn->children[i])) n++;
    return n;
}

/* Parameter position `pos` of `fn`, or NULL. */
ASTNode* fn_param_at(ASTNode* fn, int pos) {
    return ast_param_at(fn, pos);
}

/* #2644: the type at parameter position `pos` of the clause set `fn` is one
 * of (of `fn` alone for a single definition), which the prototype, the
 * dispatcher and each clause function's pattern parameters share: the
 * first clause binding a variable of a known type there gives it, else the
 * first literal or struct pattern with a type. A wildcard has none. */
static Type* clauses_param_type_at(const DefClauses* dc, ASTNode* fn, int pos) {
    int n = dc ? dc->count : 1;
    Type* pattern_type = NULL;
    for (int c = 0; c < n; c++) {
        ASTNode* p = fn_param_at(dc ? dc->nodes[c] : fn, pos);
        if (!p || !p->node_type || p->node_type->kind == TYPE_UNKNOWN ||
            p->node_type->kind == TYPE_WILDCARD) continue;
        if (p->type == AST_PATTERN_VARIABLE || p->type == AST_VARIABLE_DECLARATION)
            return p->node_type;
        if (!pattern_type) pattern_type = p->node_type;
    }
    return pattern_type;
}

/* #2897: the set generate_combined_function emits, and the types its
 * positions take (state 1: `types[pos]`, 2: none, each clause's own; 0: not
 * asked yet). Each clause function and each test of the dispatcher asks for
 * every position, and a scan of the set each time made a set's codegen grow
 * with the square of its size. The parameters' types do not change while
 * the set is emitted: the passes that retype nodes run before. */
typedef struct {
    const DefClauses* set;
    Type** types;
    char* state;
    int cap;
} ParamTypeMemo;

static ParamTypeMemo* g_param_memo;

Type* fn_param_type_at(CodeGenerator* gen, ASTNode* fn, int pos) {
    const DefClauses* dc = gen ? fn_def_clause_set(gen->program, fn) : NULL;
    Type* t;
    ParamTypeMemo* m = (dc && pos >= 0 && g_param_memo && g_param_memo->set == dc)
                           ? g_param_memo : NULL;
    if (m && pos < m->cap && m->state[pos]) {
        t = m->types[pos];
    } else {
        t = clauses_param_type_at(dc, fn, pos);
        if (m) {
            if (pos >= m->cap) {
                int cap = pos + 8;
                Type** nt = realloc(m->types, sizeof(Type*) * (size_t)cap);
                if (!nt) { fprintf(stderr, "Fatal: out of memory emitting a clause set\n"); exit(1); }
                m->types = nt;
                char* ns = realloc(m->state, (size_t)cap);
                if (!ns) { fprintf(stderr, "Fatal: out of memory emitting a clause set\n"); exit(1); }
                memset(ns + m->cap, 0, (size_t)(cap - m->cap));
                m->state = ns;
                m->cap = cap;
            }
            m->types[pos] = t;
            m->state[pos] = t ? 1 : 2;
        }
    }
    if (t) return t;
    ASTNode* own = fn_param_at(fn, pos);
    return own ? own->node_type : NULL;
}

/* The element C type of list parameter position `pos`: the element type of
 * the slice the checker gave a list pattern there (settle_list_param_types,
 * the same for every clause of a set), else int. */
static const char* fn_list_param_elem_ctype(CodeGenerator* gen, ASTNode* fn, int pos) {
    const DefClauses* dc = gen ? fn_def_clause_set(gen->program, fn) : NULL;
    int n = dc ? dc->count : 1;
    for (int c = 0; c < n; c++) {
        ASTNode* p = fn_param_at(dc ? dc->nodes[c] : fn, pos);
        if (!is_list_param_node(p)) continue;
        Type* et = p->node_type && p->node_type->kind == TYPE_ARRAY ? p->node_type->element_type
                                                                    : NULL;
        if (et && et->kind != TYPE_UNKNOWN) return get_c_type(et);
    }
    return "int";
}

/* The condition under which the argument `arg` matches the literal pattern
 * `c`: a string by content, NULL-safe, as a `match` string arm does (#2467,
 * the argument may be a magic AetherString); any other literal by value. */
static void emit_pattern_literal_test(CodeGenerator* gen, const char* arg, ASTNode* c) {
    if (c->node_type && c->node_type->kind == TYPE_STRING) {
        fprintf(gen->output, "(%s && string_equals(%s, ", arg, arg);
        emit_string_literal_node(gen, c);   /* all its bytes (#2520) */
        fprintf(gen->output, "))");
    } else {
        fprintf(gen->output, "%s == %s", arg, c->value);
    }
}

/* #2898: element `j` of the slice `slice` (C text), of element C type `et`. */
static const char* list_elem_ref(const char* slice, const char* et, int j) {
    return cg_internf("((%s*)%s.ptr)[%d]", et, slice, j);
}

/* #2898: the condition under which list pattern `p` matches the slice
 * `slice`: its length (`[]` none, `[x, y]` two, `[h|t]` one or more) and
 * each literal element it names (`[0, x]`, `[1|t]`). */
static void emit_list_pattern_test(CodeGenerator* gen, const char* slice, const char* et,
                                   ASTNode* p) {
    int named = p->type == AST_PATTERN_LIST ? p->child_count : (p->child_count > 0 ? 1 : 0);
    if (p->type == AST_PATTERN_LIST)
        fprintf(gen->output, "%s.len == %d", slice, p->child_count);
    else
        fprintf(gen->output, "%s.len >= 1", slice);
    for (int j = 0; j < named; j++) {
        ASTNode* e = p->children[j];
        if (!e || e->type != AST_PATTERN_LITERAL || !e->value || strcmp(e->value, "_") == 0) continue;
        fprintf(gen->output, " && ");
        emit_pattern_literal_test(gen, list_elem_ref(slice, et, j), e);
    }
}

/* #2898: the names list pattern `p` binds from the slice `slice`, each
 * typed as the checker typed it: an element its value, a cons pattern's
 * tail the slice of the rest. Only those `reads` mentions (a body, a
 * guard). They are borrowed, as a parameter is; one `body` rebinds takes a
 * reference of its own first (R3, own_rebound_binding_take). */
static int expr_mentions(ASTNode* expr, const char* name);

static void emit_list_pattern_bindings(CodeGenerator* gen, const char* slice, const char* et,
                                       ASTNode* p, ASTNode* reads, ASTNode* body) {
    for (int j = 0; j < p->child_count; j++) {
        ASTNode* e = p->children[j];
        if (!e || e->type != AST_PATTERN_VARIABLE || !e->value || strcmp(e->value, "_") == 0 ||
            !expr_mentions(reads, e->value)) continue;
        int tail = p->type == AST_PATTERN_CONS && j == 1;
        print_indent(gen);
        if (tail)   /* #3025: the tail keeps a read-only view's mark; #3072: it owns nothing */
            fprintf(gen->output,
                    "%s %s = aether_slice_borrowed(aether_slice_derive(%s, (%s*)%s.ptr + 1, "
                    "%s.len - 1));\n",
                    volatile_decl_type(try_volatile_qual_for(gen, e->value), "AetherSlice"),
                    e->value, slice, et, slice, slice);
        else
            fprintf(gen->output, "%s %s = %s;\n",
                    volatile_decl_type(try_volatile_qual_for(gen, e->value), et), e->value,
                    list_elem_ref(slice, et, j));
        if (e->node_type) mark_var_declared_typed(gen, e->value, e->node_type);
        else mark_var_declared(gen, e->value);
        if (body && e->node_type)
            own_rebound_binding_take(gen, e->value, e->node_type, body, e->line, e->column);
    }
}

/* A field of a struct pattern matched against a literal (`_`, typed a
 * wildcard, takes any value; the string "_" is a string). */
static int struct_field_literal(const ASTNode* sub) {
    return sub && sub->type == AST_PATTERN_LITERAL &&
           !(sub->node_type && sub->node_type->kind == TYPE_WILDCARD);
}

/* #2988: the condition under which struct pattern `p` matches the struct
 * value `val` (C text): each literal field equal, a string by content
 * (emit_pattern_literal_test), and a struct pattern over a field matching
 * that field. Writes ` && ` before each term but the first (*first). */
void emit_struct_pattern_test(CodeGenerator* gen, const char* val, ASTNode* p, int* first) {
    for (int k = 0; k < p->child_count; k++) {
        ASTNode* fp = p->children[k];
        if (!fp || fp->type != AST_ASSIGNMENT || !fp->value || fp->child_count < 1) continue;
        ASTNode* sub = fp->children[0];
        const char* field = cg_internf("%s.%s", val, fp->value);
        if (sub->type == AST_PATTERN_STRUCT) {
            emit_struct_pattern_test(gen, field, sub, first);
        } else if (struct_field_literal(sub)) {
            if (!*first) fprintf(gen->output, " && ");
            fprintf(gen->output, "(");
            emit_pattern_literal_test(gen, field, sub);
            fprintf(gen->output, ")");
            *first = 0;
        }
    }
}

/* #2988: the names struct pattern `p` binds from the struct value `val`,
 * each to its field, typed as the field; only those `reads` mentions. They
 * are borrowed, as a parameter is; one `body` rebinds takes a reference of
 * its own first (R3, own_rebound_binding_take). */
void emit_struct_pattern_bindings(CodeGenerator* gen, const char* val, ASTNode* p,
                                  ASTNode* reads, ASTNode* body) {
    for (int k = 0; k < p->child_count; k++) {
        ASTNode* fp = p->children[k];
        if (!fp || fp->type != AST_ASSIGNMENT || !fp->value || fp->child_count < 1) continue;
        ASTNode* sub = fp->children[0];
        const char* field = cg_internf("%s.%s", val, fp->value);
        if (sub->type == AST_PATTERN_STRUCT) {
            emit_struct_pattern_bindings(gen, field, sub, reads, body);
            continue;
        }
        if (sub->type != AST_PATTERN_VARIABLE || !sub->value || strcmp(sub->value, "_") == 0 ||
            !sub->node_type || !expr_mentions(reads, sub->value)) continue;
        print_indent(gen);
        if (is_fnptr_type(sub->node_type)) {
            emit_fnptr_decl(gen, sub->node_type, sub->value);
            fprintf(gen->output, " = %s;\n", field);
            register_fnptr_local(gen, sub->value, sub->node_type);
        } else {
            fprintf(gen->output, "%s %s = %s;\n",
                    volatile_decl_type(try_volatile_qual_for(gen, sub->value),
                                       get_c_type(sub->node_type)),
                    sub->value, field);
        }
        mark_var_declared_typed(gen, sub->value, sub->node_type);
        if (body) own_rebound_binding_take(gen, sub->value, sub->node_type, body, sub->line,
                                           sub->column);
    }
}

/* The value a function returns when no pattern, guard or clause matches,
 * of the type it returns (fn_result_type). A string its caller owns is a
 * copy of "" the caller may free, not the literal (#2627); so is each owned
 * string of a tuple, whose other positions are zero, as a struct's or an
 * optional's fields are (#2646: a tuple's default was a bare `0`). */
static void emit_no_match_value(CodeGenerator* gen, ASTNode* func) {
    Type* t = fn_result_type(gen, func);
    if (!t) return;
    if (t->kind == TYPE_STRING && function_def_returns_heap_string(gen, func)) {
        /* Marked like its other returns when used as a fn value (#2586). */
        if (fn_value_name(func->value))
            fprintf(gen->output, "aether_fnptr_give(aether_uniform_heap_str(\"\", 0))");
        else
            fprintf(gen->output, "aether_uniform_heap_str(\"\", 0)");
        return;
    }
    if (t->kind == TYPE_TUPLE) {
        fprintf(gen->output, "(%s){", get_c_type(t));
        int any = 0;
        for (int p = 0; p < t->tuple_count; p++) {
            Type* et = t->tuple_types ? t->tuple_types[p] : NULL;
            if (!et || et->kind != TYPE_STRING) continue;
            fprintf(gen->output, "%s ._%d = %s", any ? "," : "", p,
                    function_def_returns_heap_at(gen, func, p)
                        ? "aether_uniform_heap_str(\"\", 0)" : "\"\"");
            any = 1;
        }
        fprintf(gen->output, "%s}", any ? " " : "0");
        return;
    }
    if (t->kind == TYPE_STRUCT || t->kind == TYPE_OPTIONAL) {
        fprintf(gen->output, "(%s){0}", get_c_type(t));
        return;
    }
    generate_default_return_value(gen, t);
}

/* Emit `func`. A single definition is the C function of its name and tests
 * its own literal patterns and guard on entry. With `clause_cname`, `func`
 * is one clause of a set (#2644), emitted as the static C function of that
 * name with the whole setup a single function gets: the dispatcher
 * (generate_combined_function) has already matched its patterns and guard,
 * which are not tested again, and its return type is the set's. */
static void emit_function(CodeGenerator* gen, ASTNode* func, const char* clause_cname) {
    if (!func || (func->type != AST_FUNCTION_DEFINITION && func->type != AST_BUILDER_FUNCTION)) return;
    int as_clause = clause_cname != NULL;

    // Emit a `#line` directive at the function's definition line so
    // codegen sees a clean reset every time it crosses into a new
    // function — important when the merged program intermixes
    // user-written and module-imported functions in arbitrary order.
    codegen_maybe_emit_line(gen, func);
    codegen_note_diag_pos(func);
    codegen_note_diag_func(func->value);

    // If function returns a tuple with UNKNOWN elements, scan all returns and merge
    if (func->node_type && func->node_type->kind == TYPE_TUPLE) {
        merge_return_tuple_types(func, func->node_type);
    }
    // Determine return type:
    //   - unannotated + has `return <value>` → int (legacy default).
    //   - unannotated + no return-with-value → void. Without this,
    //     the unresolved-type fallback emitted `int` and the C
    //     compiler warned `non-void function does not return a value`
    //     (issue #354). Functions like `wait_for_next_round` whose
    //     bodies are pure side-effect get a clean void signature.
    // A clause returns what its set does (fn_result_type, #2645).
    Type* result = fn_result_type(gen, func);
    // Multi-value return: ensure the `_tuple_T1_T2` typedef is in
    // scope before the signature references it. The return-statement
    // path also calls this when emitting `return (_tuple_X){a, b};`,
    // but the signature is rendered first (#285).
    if (result && result->kind == TYPE_TUPLE) {
        ensure_tuple_typedef(gen, result);
    }

    // Track current function's return type for multi-return codegen. Put
    // back when the function is done: left set, main() emitted after a
    // `T!` function took its `x!` for a propagation and returned the
    // result tuple from main.
    Type* prev_func_return_type = gen->current_func_return_type;
    gen->current_func_return_type = (as_clause && result) ? result : func->node_type;
    // Track the function's AST node so AST_RETURN_STATEMENT codegen
    // can find any `ensures` clauses attached to it (issue #348).
    // A clause is its own node, classified with its set (#2627).
    ASTNode* prev_current_function = gen->current_function;
    gen->current_function = func;
    gen->current_origin_module = func->origin_module;
    /* #2513: the function's variables, as discover_closures_scoped named
     * its scope (a clause its own, #2644). */
    const char* scope = fn_scope_name(gen->program, func);
    const char* prev_closure_var_scope = gen->closure_var_scope;
    gen->closure_var_scope = scope;

    // Functions cloned from imported modules are emitted with the C
    // `static` storage class so each translation unit gets a private copy.
    // Without this, linking multiple .o files that all import the same
    // SDK module produces duplicate symbol errors on linkers that don't
    // support GNU's --allow-multiple-definition (notably macOS ld64).
    //
    // Exception: `@c_callback` (#235) demands an externally-visible
    // symbol — the whole point of the annotation is that the function
    // can be referenced as a function pointer from across the linkage
    // boundary, so it must NOT be static even when imported.
    // Trailing-underscore convention `foo_` marks a function as
    // file-local — the same convention emit_lib_alias_stubs honours
    // by skipping the aether_<name> alias. Emit as `static` so two
    // .ae files in the same namespace bundle / [[bin]] can each
    // declare their own `record_start_` / `helper_` without the
    // generated C colliding at link time. Closes #279.
    // A clause function is static whatever its set's linkage: only the
    // set's dispatcher calls it.
    if (gen->fn_cname_override) {
        // A function's view body (#3029): only its own entry calls it, and
        // an @inline function's entry takes it in with the rest (#3849).
        fprintf(gen->output, fn_is_forced_inline(func) ? "static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED "
                                                       : "static AETHER_MAYBE_UNUSED ");
    } else if (as_clause) {
        fprintf(gen->output, fn_body_inlinable(func) ? "static inline AETHER_MAYBE_UNUSED "
                                                     : "static AETHER_MAYBE_UNUSED ");
    } else if (fn_is_forced_inline(func)) {
        // #3849: the function, or, where it keeps an external symbol, its
        // body (fn_inline_split; emit_symbol_definition follows it).
        fprintf(gen->output, "static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED ");
    } else if (fn_has_internal_linkage(func)) {
        fprintf(gen->output, fn_is_inline_candidate(func) ? "static inline AETHER_MAYBE_UNUSED "
                                                          : "static AETHER_MAYBE_UNUSED ");
    } else if (is_c_callback(func)) {
        // A @c_callback keeps an external, verbatim C symbol so the C side can
        // bind it by name — it CANNOT be static. But when a module carrying one
        // (e.g. std.cryptography.tls13_client's aether_pure_tls_client_* bridge)
        // is pulled into more than one translation unit — two TUs that both
        // transitively import std.http.client — each emits the same external
        // definition and they collide at link ("multiple definition of
        // aether_pure_tls_client_send"). Emit the definition weak so duplicate
        // copies dedupe at link while the symbol stays externally addressable.
        // (#2041-adjacent: asks/pure-tls-client-defined-non-static-in-every-tu.)
        fprintf(gen->output, "AETHER_WEAK_DEF ");
    } else if (fn_own_body_split(gen, func)) {
        // #4187: `static` when optimising, and then emit_symbol_definition
        // follows it; otherwise the function itself, its body's name a macro
        // for its own.
        fprintf(gen->output, "AETHER_OWN_BODY ");
    } else if (lib_fn_is_local(gen, func)) {
        fprintf(gen->output, "AETHER_LIB_LOCAL ");
    }

    /* Issue #501 follow-up: mark the names this function's `try` bodies
     * write before anything is declared, the parameters in the signature
     * included: a parameter is a local of the function, and one a `try`
     * body writes is volatile as any other is (#2690), so that after a
     * panic it and its ownership flag agree. */
    clear_try_clobbered_vars(gen);
    for (int i = func->child_count - 1; i >= 0; i--) {
        if (func->children[i] && func->children[i]->type == AST_BLOCK) {
            mark_try_clobbered_vars(gen, func->children[i]);
            break;
        }
    }

    if (result) fprintf(gen->output, "%s", c_result_type(result));
    else fprintf(gen->output, "void");
    // For @c_callback, emit the chosen C symbol verbatim (no namespace
    // mangling); the symbol is what other translation units reach for
    // when they take the address of this function.
    const char* cb_sym = c_callback_symbol(func);
    fprintf(gen->output, " %s(", gen->fn_cname_override ? gen->fn_cname_override
                                 : as_clause ? clause_cname
                                 : fn_inline_split(func) ? fn_inline_body_name(func)
                                 : fn_own_body_split(gen, func) ? fn_own_body_name(func)
                                 : (cb_sym ? cb_sym : safe_c_name(func->value)));

    // Generate parameters - handle pattern matching. A parameter's C name
    // carries its position: `_ae_pattern_<pos>` for a literal or struct
    // pattern, `_list_<pos>` (a slice) for a list pattern.
    int param_count = 0;
    ASTNode* body = NULL;
    // Track the C name of the last emitted named parameter — needed as
    // the second argument to va_start() if this function is variadic.
    const char* last_param_cname = "";
    char** promoted = NULL;
    int promoted_count = 0;
    get_promoted_names_for_func(gen, scope, &promoted, &promoted_count);

    for (int i = 0; i < func->child_count; i++) {
        ASTNode* child = func->children[i];

        if (child->type == AST_GUARD_CLAUSE) {
            // has_guards = 1;  // Reserved for future optimization
            continue;
        }

        if (child->type == AST_BLOCK) {
            body = child;
            continue;
        }

        // Handle different parameter pattern types
        if (child->type == AST_PATTERN_VARIABLE ||
            child->type == AST_VARIABLE_DECLARATION) {
            if (param_count > 0) fprintf(gen->output, ", ");
            /* #750: a `fn(...)->R` parameter must emit the typed C
             * function-pointer declarator `R (*name)(T1,T2)` — the name
             * sits inside the `(*...)`, so the plain type+name path below
             * can't express it. */
            if (is_fnptr_type(child->node_type)) {
                /* The qualifier of the pointer sits inside the `(*...)`. */
                const char* vq = try_volatile_qual_for(gen, child->value);
                emit_fnptr_decl(gen, child->node_type,
                                vq[0] && child->value ? cg_internf("volatile %s", child->value)
                                                      : child->value);
                last_param_cname = child->value ? child->value : "";
                param_count++;
                continue;
            }
            /* #2516: `E _param_xs[N]`; the body copies it (or seeds a cell). */
            if (is_sized_array_param(child->node_type) && child->value) {
                emit_sized_array_param_declarator(gen, child->node_type, child->value);
                last_param_cname = cg_internf("_param_%s", child->value);
                param_count++;
                continue;
            }
            /* An unannotated clause parameter takes its position's type
             * across the set, which the dispatcher passes (#2644). */
            generate_type(gen, (as_clause && (!child->node_type ||
                                              child->node_type->kind == TYPE_UNKNOWN))
                                   ? fn_param_type_at(gen, func, param_count)
                                   : child->node_type);
            // If this parameter is a Route 1 promoted name in this function,
            // emit it as `_param_<name>` so the body's heap cell can use
            // the short name. Body prologue below does
            // `T* name = malloc(...); *name = _param_name;`.
            int is_promoted = 0;
            for (int pp = 0; pp < promoted_count; pp++) {
                if (promoted[pp] && child->value &&
                    strcmp(promoted[pp], child->value) == 0) {
                    is_promoted = 1;
                    break;
                }
            }
            if (is_promoted) {
                fprintf(gen->output, " _param_%s", child->value);
                last_param_cname = cg_internf("_param_%s", child->value);
            } else {
                /* A parameter a `try` body writes is volatile, as a local
                 * is (#2690): `const char* volatile s`, `P volatile p`. A
                 * prototype's parameters stay unqualified, which C counts
                 * as the same type. */
                fprintf(gen->output, "%s %s",
                        try_volatile_qual_for(gen, child->value)[0] ? " volatile" : "",
                        child->value);
                last_param_cname = child->value ? child->value : "";
            }
            param_count++;
        } else if (child->type == AST_PATTERN_LITERAL) {
            // Pattern literal becomes regular parameter, of its position's
            // type across a clause set (a wildcard has none of its own).
            if (param_count > 0) fprintf(gen->output, ", ");
            generate_type(gen, as_clause ? fn_param_type_at(gen, func, param_count)
                                         : child->node_type);
            fprintf(gen->output, " _ae_pattern_%d", param_count);
            last_param_cname = cg_internf("_ae_pattern_%d", param_count);
            param_count++;
        } else if (child->type == AST_PATTERN_STRUCT) {
            /* The struct the checker resolved the pattern's name to, under
             * its C name (#2988), of its position across a clause set. */
            if (param_count > 0) fprintf(gen->output, ", ");
            Type* st = as_clause ? fn_param_type_at(gen, func, param_count) : child->node_type;
            if (st && st->kind == TYPE_STRUCT) generate_type(gen, st);
            else fprintf(gen->output, "%s", child->value);
            fprintf(gen->output, " _ae_pattern_%d", param_count);
            last_param_cname = cg_internf("_ae_pattern_%d", param_count);
            param_count++;
        } else if (child->type == AST_PATTERN_LIST || child->type == AST_PATTERN_CONS) {
            /* #2898: a list pattern takes a slice, as a `T[]` parameter
             * does, so a call passes it the slice the checker made of its
             * argument. It was a pointer and a length no call site gave. */
            if (param_count > 0) fprintf(gen->output, ", ");
            fprintf(gen->output, "AetherSlice _ae_list_%d", param_count);
            last_param_cname = cg_internf("_ae_list_%d", param_count);
            param_count++;
        }
    }

    // Builder functions get hidden void* _builder as last parameter
    if (func->type == AST_BUILDER_FUNCTION) {
        if (param_count > 0) fprintf(gen->output, ", ");
        fprintf(gen->output, "void* _builder");
        param_count++;
    }
    // C-variadic function (Aether `f(..., ...)`): trailing `...`. C
    // requires at least one named parameter before it.
    int is_variadic = (annotation_has_marker(func->annotation, "varargs")
                       && last_param_cname[0] != '\0');
    if (is_variadic) {
        if (param_count > 0) fprintf(gen->output, ", ");
        fprintf(gen->output, "...");
        param_count++;
    }
    if (param_count == 0) {
        fprintf(gen->output, "void");
    }

    fprintf(gen->output, ") {\n");

    /* #3029: one test of the sentinel at entry. Every slice parameter the
     * body indexes an unbounded view: the view body runs instead, with the
     * arguments as they arrived. Otherwise this checked body does. */
    if (gen->slice_view_dispatch_count > 0) {
        fprintf(gen->output, "    if (");
        for (int k = 0; k < gen->slice_view_dispatch_count; k++) {
            fprintf(gen->output, "%s%s.len == AETHER_SLICE_UNBOUNDED", k ? " && " : "",
                    gen->slice_view_dispatch[k]);
        }
        fprintf(gen->output, ") %s%s__aether_view(", result ? "return " : "{ ",
                safe_c_name(func->value));
        int na = 0;
        for (int i = 0; i < func->child_count; i++) {
            ASTNode* child = func->children[i];
            if (!child || !child->value || (child->type != AST_PATTERN_VARIABLE &&
                                            child->type != AST_VARIABLE_DECLARATION)) continue;
            int is_promoted = 0;
            for (int pp = 0; pp < promoted_count; pp++)
                if (promoted[pp] && strcmp(promoted[pp], child->value) == 0) is_promoted = 1;
            fprintf(gen->output, "%s%s%s", na ? ", " : "",
                    (is_promoted || is_sized_array_param(child->node_type)) ? "_param_" : "",
                    child->value);
            na++;
        }
        fprintf(gen->output, result ? ");\n" : "); return; }\n");
    }

    /* std.mem scalar accessors: emit the body inline instead of the extern
     * call (#1733).
     *
     * These wrappers are already emitted `static` into the consumer's own
     * translation unit, so gcc can inline THEM — but each body is a call to
     * aether_mem_* in libaether.a, which no -O level can inline across the
     * static-library boundary (short of LTO, which the toolchain does not
     * do). In a per-pixel loop that call IS the cost: measured on a
     * 640x480x4 composite loop, 60 frames took 215 ms with 12 accessor
     * calls in the inner loop, and 29 ms with the same bodies inlined --
     * 7.4x, with the null contract fully preserved.
     *
     * Semantics are copied verbatim from std/mem/aether_mem.c, INCLUDING
     * the null returns, which are asymmetric: reads return -1, writes
     * return 0. The extern symbols stay in the runtime for existing
     * binaries and FFI consumers; this changes only what this wrapper's
     * body compiles to.
     *
     * The table also covers ptr_to_long / long_to_ptr, get_ptr / set_ptr and
     * the int8/uint8/int16/uint16/uint32 widths (see MEM_ACCESSOR_BODIES). */
    if (!as_clause && emit_mem_accessor_body(gen, func)) {
        fprintf(gen->output, "}\n\n");
        gen->current_function = prev_current_function;
        gen->current_func_return_type = prev_func_return_type;
        gen->closure_var_scope = prev_closure_var_scope;
        return;
    }

    indent(gen);
    // Variadic prologue: declare the hidden va_list and prime it from
    // the last named parameter. va_start()/va_arg()/va_end() in the
    // body operate on `&__ae_va`.
    if (is_variadic) {
        fprintf(gen->output, "    va_list __ae_va; va_start(__ae_va, %s);\n",
                last_param_cname);
    }
    clear_declared_vars(gen);  // Reset for each function
    clear_fnptr_locals(gen);   // #2130: fn-typed parameters/locals are this function's
    clear_heap_string_vars(gen);
    clear_captured_string_params(gen);

    // Mark function parameters as declared so they aren't re-declared
    // (e.g., by hoist_loop_vars when a parameter is reassigned in a loop).
    for (int i = 0; i < func->child_count; i++) {
        ASTNode* child = func->children[i];
        if (!child) continue;
        if ((child->type == AST_PATTERN_VARIABLE || child->type == AST_VARIABLE_DECLARATION)
            && child->value) {
            /* #2516: an array parameter records its type, which a whole-
             * array store reads its length and element type from. */
            if (is_sized_array_param(child->node_type))
                mark_var_declared_typed(gen, child->value, child->node_type);
            else
                mark_var_declared(gen, child->value);
            /* #750: register a `fn(...)->R` parameter in the fn-ptr
             * registry so a call through it (`cb(a,b)`) lowers via the
             * same typed indirect-call path as fn-ptr locals
             * (codegen_expr.c), not a bare `cb(a,b)` against a void*. */
            if (is_fnptr_type(child->node_type)) {
                register_fnptr_local(gen, child->value, child->node_type);
            }
        }
    }

    /* `return E from f`, in f: the slot of this activation, which the calls
     * that may return from f are handed the address of (emit_from_checks). */
    if (func->value && return_from_is_target(func->value)) {
        print_line(gen, "_AeFrom_%s _ae_slot_%s = {0};", func->value, func->value);
        print_line(gen, "void* " RETURN_FROM_SLOT "%s = &_ae_slot_%s;", func->value, func->value);
        print_line(gen, "(void)" RETURN_FROM_SLOT "%s;", func->value);
        Type* st = create_type(TYPE_PTR);
        mark_var_declared_typed(gen, cg_internf(RETURN_FROM_SLOT "%s", func->value), st);
        free_type(st);
    }

    /* A builder's hidden `void* _builder` parameter is one of its locals
     * as much as a named one: a `defer` reading it is journaled with a
     * panic thunk (#2923) that copies each local it reads out of a cell, and
     * one the codegen did not know about was left out of the cell, so the
     * thunk named an undeclared `_builder`. */
    if (func->type == AST_BUILDER_FUNCTION) {
        Type* bt = create_type(TYPE_PTR);
        mark_var_declared_typed(gen, "_builder", bt);
        free_type(bt);
    }

    // Reset defer state for new function and enter function scope
    gen->defer_count = 0;
    gen->scope_depth = 0;
    enter_scope(gen);

    // Route 1: for any parameter whose name is in this function's
    // promoted set, the signature was emitted as `_param_<name>`. Emit a
    // heap cell `T* name = malloc(...); *name = _param_name;` and push a
    // defer so the rest of the body can use the short name through the
    // promotion-aware access path. Must happen AFTER enter_scope so the
    // defer lands in this function's scope, not the caller's.
    for (int i = 0; i < func->child_count; i++) {
        ASTNode* child = func->children[i];
        if (!child) continue;
        if ((child->type == AST_PATTERN_VARIABLE || child->type == AST_VARIABLE_DECLARATION)
            && child->value) {
            int is_promoted = 0;
            for (int pp = 0; pp < promoted_count; pp++) {
                if (promoted[pp] &&
                    strcmp(promoted[pp], child->value) == 0) {
                    is_promoted = 1;
                    break;
                }
            }
            if (is_promoted) {
                const char* c_type = "int";
                if (child->node_type && child->node_type->kind != TYPE_UNKNOWN) {
                    c_type = get_c_type(child->node_type);
                }
                const char* param_cname = cg_internf("_param_%s", child->value);
                print_indent(gen);
                /* #3568: a `@keep` slice parameter holds a reference the
                 * caller gave it, which its cell takes over: the cell's
                 * last holder gives it back. Copied in, the parameter's own
                 * was never given back. */
                if (type_is_slice(child->node_type) && child->annotation &&
                    (strstr(child->annotation, "keep_param") ||
                     strstr(child->annotation, "frees_param")))
                    emit_promoted_cell_declaration(gen, child->value, c_type, NULL, NULL,
                                                   param_cname, child->line, child->column);
                else
                    emit_promoted_param_cell(gen, child->value, c_type, param_cname,
                                             child->line, child->column);
            } else if (is_sized_array_param(child->node_type)) {
                print_indent(gen);
                emit_sized_array_param_copy(gen, child->node_type, child->value, body);   /* #2516 */
            }
            /* R3: a struct parameter borrows its caller's value. One the
             * body writes into (struct_param_written) is made a value of its
             * own on entry and destroyed at its exit, so a store releases
             * nothing of the caller's; so is a promoted cell, which the
             * closures sharing it release. */
            const char* owning = struct_owning_strings(gen, child->node_type);
            if (owning && child->type == AST_PATTERN_VARIABLE) {
                ASTNode* fbody = NULL;
                for (int b = func->child_count - 1; b >= 0 && !fbody; b--) {
                    if (func->children[b] && func->children[b]->type == AST_BLOCK)
                        fbody = func->children[b];
                }
                if (is_promoted || struct_param_written(fbody, child->value)) {
                    const char* lv = is_promoted ? cg_internf("(*%s)", child->value)
                                                 : child->value;
                    print_indent(gen);
                    fprintf(gen->output, "%s = _aether_copy_%s(%s);\n", lv, owning, lv);
                    if (!is_promoted)
                        push_struct_destroy_defer(gen, child->value, child->node_type,
                                                  child->line, child->column);
                }
            }
            if (!is_promoted && child->type == AST_PATTERN_VARIABLE && body)
                own_rebound_binding_take(gen, child->value, child->node_type, body,
                                         child->line, child->column);
        }
    }

    // Generate pattern matching checks. A clause's were made by its
    // dispatcher; its pattern parameters are then only bound or unused.
    int pos = 0;

    for (int i = 0; i < func->child_count; i++) {
        ASTNode* child = func->children[i];
        if (!is_param_node(child) && child->type != AST_GUARD_CLAUSE) continue;

        if (child->type == AST_PATTERN_LITERAL && as_clause) {
            print_line(gen, "(void)_ae_pattern_%d;", pos);
        } else if (child->type == AST_PATTERN_LITERAL &&
            strcmp(child->value, "_") != 0) {
            // Generate pattern match check (#2913: a string compares by
            // content, as in a clause set's dispatcher)
            char arg[32];
            snprintf(arg, sizeof(arg), "_ae_pattern_%d", pos);
            print_indent(gen);
            fprintf(gen->output, "if (!(");
            emit_pattern_literal_test(gen, arg, child);
            fprintf(gen->output, ")) return ");
            emit_no_match_value(gen, func);
            fprintf(gen->output, ";\n");
        }

        /* A list pattern (#2898): a single definition tests its slice here,
         * a clause's dispatcher did; either binds the names its body reads. */
        if (is_list_param_node(child)) {
            const char* slice = cg_internf("_ae_list_%d", pos);
            const char* et = fn_list_param_elem_ctype(gen, func, pos);
            if (!as_clause) {
                print_indent(gen);
                fprintf(gen->output, "if (!(");
                emit_list_pattern_test(gen, slice, et, child);
                fprintf(gen->output, ")) return ");
                emit_no_match_value(gen, func);
                fprintf(gen->output, ";\n");
            }
            emit_list_pattern_bindings(gen, slice, et, child, body, body);
        }

        /* A struct pattern (#2988), the same way: its literal fields tested
         * here or by the dispatcher, its names bound. */
        if (child->type == AST_PATTERN_STRUCT) {
            const char* val = cg_internf("_ae_pattern_%d", pos);
            if (!as_clause && ast_struct_pattern_tests(child)) {
                int first = 1;
                print_indent(gen);
                fprintf(gen->output, "if (!(");
                emit_struct_pattern_test(gen, val, child, &first);
                fprintf(gen->output, ")) return ");
                emit_no_match_value(gen, func);
                fprintf(gen->output, ";\n");
            }
            emit_struct_pattern_bindings(gen, val, child, body, body);
        }

        if (is_param_node(child)) pos++;

        // Generate guard clause check
        if (!as_clause && child->type == AST_GUARD_CLAUSE && child->child_count > 0) {
            print_indent(gen);
            fprintf(gen->output, "if (!(");
            generate_expression(gen, child->children[0]);
            fprintf(gen->output, ")) return ");
            emit_no_match_value(gen, func);
            fprintf(gen->output, ";\n");
        }
    }

    // Publish this function's promoted-captures set so var decls malloc
    // heap cells and reads/writes dereference. (Route 1.)
    char** prev_promoted = gen->current_promoted_captures;
    int prev_promoted_count = gen->current_promoted_capture_count;
    gen->current_promoted_captures = promoted;
    gen->current_promoted_capture_count = promoted_count;

    // Issue #348 — emit `requires` precondition checks at function
    // entry. Each AST_REQUIRES_CLAUSE child of the function carries
    // a single boolean-expression child; codegen emits
    //   if (!(<expr>)) aether_panic("precondition violation: <expr> in <fn>");
    // immediately after parameters are declared and before any
    // user code runs. Skipped entirely when --no-contracts is set.
    // A clause's are its own: they run when its dispatcher picks it.
    if (!gen->no_contracts) {
        emit_contract_preconditions(gen, func);
    }
    emit_entry_checks(gen, func, body);

    // Generate body
    if (body) {
        // Pre-hoist variables first-declared inside if-statement
        // branches whose use escapes the if-block. Without this, the
        // generated C scopes them too tightly and post-block reads
        // fail to compile. See #278.
        if (body->type == AST_BLOCK) {
            gen->hoist_scope_body = body;
            /* The names the body's `try` bodies write were marked before
             * the signature, so the hoists below declare them volatile
             * too (#2690). */
            hoist_if_branch_vars(gen, body);
            // Pre-hoist every string variable in the body to function
            // scope so it is visible across every nesting depth (#405).
            // The first-decl codegen path becomes an assignment after
            // this. See codegen_stmt.c::hoist_heap_string_trackers.
            hoist_heap_string_trackers(gen, body);
            // `string?` locals: declared at function scope with their drop.
            hoist_opt_string_locals(gen, body);
            // Every string local releases what it holds when the function
            // exits, by every path (R2), and is journaled for a panic.
            push_heap_string_exit_free_defers(gen, body);
            hoist_owned_locals(gen, body);   /* #3142 */
            push_builder_config_exit_release(gen, func, body);   /* #2871 */
        }
        // If body is a block, it handles its own scope
        // If not a block, we still need to generate the statements
        // A block body's statements are generated without the extra
        // braces, since we're already in the function body, and with
        // the index facts the function's `requires` enforces.
        codegen_function_body(gen, func, body);
    }

    // Emit function-level defers at implicit return (end of function)
    exit_scope(gen);

    /* #2645: a clause that returns nothing, in a set that returns a value,
     * gives its caller the default when it ends. */
    if (as_clause && result && !has_return_value(func)) {
        print_indent(gen);
        fprintf(gen->output, "return ");
        emit_no_match_value(gen, func);
        fprintf(gen->output, ";\n");
    } else if (gen->emit_lib && result && result->kind != TYPE_VOID && body &&
               body->type == AST_BLOCK && body->child_count > 0) {
        /* A body that ends in a loop nothing leaves needs no return. Under
         * --emit=lib a deadline or a cancel leaves each loop at its head,
         * and the call then ends here: it returns its result's zero value,
         * as the export's wrapper does, instead of falling off the end of a
         * function that returns one. */
        ASTNode* last = body->children[body->child_count - 1];
        if (last && (last->type == AST_WHILE_LOOP || last->type == AST_FOR_LOOP) &&
            !stmt_can_complete(gen->program, last)) {
            print_indent(gen);
            fprintf(gen->output, "return ");
            if (result->kind == TYPE_FUNCTION)
                fprintf(gen->output, "(%s){0}", get_c_type(result));
            else
                emit_no_match_value(gen, func);
            fprintf(gen->output, ";\n");
        }
    }

    gen->current_promoted_captures = prev_promoted;
    gen->current_promoted_capture_count = prev_promoted_count;
    gen->current_function = prev_current_function;
    gen->current_func_return_type = prev_func_return_type;
    gen->closure_var_scope = prev_closure_var_scope;

    unindent(gen);
    print_line(gen, "}");
    print_line(gen, "");
}

/* ---- #3029: versioning on the unbounded-view sentinel ---------------------
 *
 * A function whose caller the C compiler cannot see (another translation
 * unit, a function pointer, a library boundary) cannot tell a bounded slice
 * from an unbounded view (`p as T[]`, its length the sentinel), so every
 * index of a slice parameter tests the sentinel and then the bound, and the
 * loop around it does not vectorize: 4.2x on an int sum and 6.4x on an f32
 * map at -O3 (the issue's table). Such a function is emitted twice: a view
 * body, where every slice parameter it indexes is a view and an index is
 * the element's address with no test (a view has no length to test, which
 * is what the checked access does with it too), and the function itself,
 * whose entry tests the sentinel once and calls the view body when every
 * one of them is a view, and runs its own checked body otherwise. Per
 * function, not per loop: a body's declarations, defers and labels are the
 * function's. A slice the function binds again, takes the address of, or
 * that a closure inside it captures, is not versioned. */

/* Whether `operand`, under any member accesses, is the identifier `name`:
 * `&xs` or `&xs.field`, the address of the slice itself rather than of an
 * element. */
static int view_param_address_of(ASTNode* operand, const char* name) {
    while (operand && operand->type == AST_MEMBER_ACCESS && operand->child_count > 0)
        operand = operand->children[0];
    return operand && operand->type == AST_IDENTIFIER && operand->value &&
           strcmp(operand->value, name) == 0;
}

/* Whether `node` binds, assigns or names `name` other than by reading it,
 * or takes its address: through the address the slice can be made
 * bounded after the entry's test, and the view body would index it with
 * no check. */
static int view_param_rebound(ASTNode* node, const char* name) {
    if (!node) return 0;
    if (node->value && node->type != AST_IDENTIFIER && strcmp(node->value, name) == 0) return 1;
    if (node->type == AST_UNARY_EXPRESSION && node->value && strcmp(node->value, "&") == 0 &&
        node->child_count > 0 && view_param_address_of(node->children[0], name)) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (view_param_rebound(node->children[i], name)) return 1;
    return 0;
}

/* Whether `node` indexes the identifier `name`. */
static int view_param_indexed(ASTNode* node, const char* name) {
    if (!node) return 0;
    if (node->type == AST_ARRAY_ACCESS && node->child_count >= 2 && node->children[0] &&
        node->children[0]->type == AST_IDENTIFIER && node->children[0]->value &&
        strcmp(node->children[0]->value, name) == 0) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (view_param_indexed(node->children[i], name)) return 1;
    return 0;
}

/* Whether `node` holds a closure or a quote: a body of its own, emitted
 * once, which a second copy of the function must not emit again. */
static int view_body_has_closure(ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_CLOSURE) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (view_body_has_closure(node->children[i])) return 1;
    return 0;
}

/* The slice parameters of `func` that its body indexes and never binds
 * again, at most `max`; 0 when the function is not one to version. */
static int slice_view_params(CodeGenerator* gen, ASTNode* func, const char** out, int max) {
    if (!func || func->type != AST_FUNCTION_DEFINITION || !func->value) return 0;
    if (annotation_has_marker(func->annotation, "varargs") || is_c_callback(func)) return 0;
    ASTNode* body = NULL;
    for (int i = 0; i < func->child_count; i++) {
        ASTNode* child = func->children[i];
        if (!child) return 0;
        if (child->type == AST_BLOCK) {
            body = child;
        } else if (child->type != AST_PATTERN_VARIABLE &&
                   child->type != AST_VARIABLE_DECLARATION) {
            return 0;   // a pattern or a guard: a clause shape, dispatched elsewhere
        }
    }
    if (!body || view_body_has_closure(body)) return 0;
    char** promoted = NULL;
    int promoted_count = 0;
    get_promoted_names_for_func(gen, fn_scope_name(gen->program, func), &promoted, &promoted_count);
    int n = 0;
    for (int i = 0; i < func->child_count && n < max; i++) {
        ASTNode* child = func->children[i];
        if (child->type == AST_BLOCK || !child->value || !type_is_slice(child->node_type)) continue;
        int is_promoted = 0;
        for (int p = 0; p < promoted_count; p++)
            if (promoted[p] && strcmp(promoted[p], child->value) == 0) is_promoted = 1;
        if (is_promoted || view_param_rebound(body, child->value)) continue;
        if (view_param_indexed(body, child->value)) out[n++] = child->value;
    }
    return n;
}

/* #3849: the external definition of a function whose body is a static
 * function of its own: an @inline one that keeps its symbol
 * (fn_inline_split), or a recursive one (fn_own_body_split, #4187). Its own name, linkage and signature, spelled as
 * its prototype spells them (generate_program), and a body that calls the
 * body, which C puts in it where the body is always-inline. Calls in the unit name the body
 * (call_c_name); a C caller, the function's address and a library's alias
 * reach this one. It owns nothing of its own: the arguments go to the body
 * as they came and the result comes back as it left. */
static void emit_symbol_definition(CodeGenerator* gen, ASTNode* func) {
    int own_body = fn_own_body_split(gen, func);
    if (!own_body && !fn_inline_split(func)) return;
    if (own_body) fprintf(gen->output, "#ifdef AETHER_OWN_BODIES\n");
    if (is_c_callback(func)) fprintf(gen->output, "AETHER_WEAK_DEF ");
    else if (lib_fn_is_local(gen, func)) fprintf(gen->output, "AETHER_LIB_LOCAL ");
    emit_fn_result_c_type(gen, func);
    const char* cb_sym = c_callback_symbol(func);
    fprintf(gen->output, " %s(", cb_sym ? cb_sym : safe_c_name(func->value));
    int npos = fn_param_count(func);
    for (int p = 0; p < npos; p++) {
        if (p > 0) fprintf(gen->output, ", ");
        Type* t = fn_param_type_at(gen, func, p);
        if (is_fnptr_type(t)) {
            emit_fnptr_decl(gen, t, cg_internf("_ae_arg%d", p));
        } else if (is_sized_array_param(t)) {
            fprintf(gen->output, "%s _ae_arg%d[%d]", get_c_type(t->element_type), p, t->array_size);
        } else {
            generate_type(gen, t);
            fprintf(gen->output, " _ae_arg%d", p);
        }
    }
    if (npos == 0) fprintf(gen->output, "void");
    fprintf(gen->output, ") {\n    %s%s(", fn_result_type(gen, func) ? "return " : "",
            own_body ? fn_own_body_name(func) : fn_inline_body_name(func));
    for (int p = 0; p < npos; p++) fprintf(gen->output, "%s_ae_arg%d", p ? ", " : "", p);
    fprintf(gen->output, own_body ? ");\n}\n#endif\n\n" : ");\n}\n\n");
}

void generate_function_definition(CodeGenerator* gen, ASTNode* func) {
    /* Every slice parameter the body indexes (#3574): 8 slots versioned
     * the first 8 and left the rest to the plain copy. */
    const char** views = (const char**)aether_xrealloc(
        NULL, sizeof(char*) * (size_t)(func && func->child_count > 0 ? func->child_count : 1));
    int nviews = slice_view_params(gen, func, views, func ? func->child_count : 0);
    if (nviews > 0) {
        gen->slice_view_names = views;
        gen->slice_view_count = nviews;
        gen->fn_cname_override = cg_internf("%s__aether_view", safe_c_name(func->value));
        /* The same source is rendered twice: the view body reports
         * nothing, and the function's own body, emitted next, reports
         * every diagnostic once. */
        aether_diagnostics_set_muted(1);
        emit_function(gen, func, NULL);
        aether_diagnostics_set_muted(0);
        gen->slice_view_names = NULL;
        gen->slice_view_count = 0;
        gen->fn_cname_override = NULL;
        gen->slice_view_dispatch = views;
        gen->slice_view_dispatch_count = nviews;
        emit_function(gen, func, NULL);
        gen->slice_view_dispatch = NULL;
        gen->slice_view_dispatch_count = 0;
        free(views);
        emit_symbol_definition(gen, func);
        return;
    }
    free(views);
    emit_function(gen, func, NULL);
    emit_symbol_definition(gen, func);
}

/* Does `expr` name `name`, as a value or as the function it calls? */
static int expr_mentions(ASTNode* expr, const char* name) {
    if (!expr || !name) return 0;
    if ((expr->type == AST_IDENTIFIER || expr->type == AST_FUNCTION_CALL) &&
        expr->value && strcmp(expr->value, name) == 0) return 1;
    for (int i = 0; i < expr->child_count; i++)
        if (expr_mentions(expr->children[i], name)) return 1;
    return 0;
}

/* Declare `name` of type `t` as the dispatcher's parameter `src`, for a
 * guard to read. A fixed-size array arrives as a pointer to its first
 * element. */
static void emit_guard_binding(CodeGenerator* gen, Type* t, const char* name, const char* src) {
    print_indent(gen);
    if (is_fnptr_type(t)) {
        emit_fnptr_decl(gen, t, name);
    } else if (is_sized_array_param(t)) {
        fprintf(gen->output, "%s* %s", get_c_type(t->element_type), name);
    } else {
        fprintf(gen->output, "%s %s", (t && t->kind != TYPE_UNKNOWN) ? get_c_type(t) : "int", name);
    }
    fprintf(gen->output, " = %s; (void)%s;\n", src, name);
    mark_var_declared(gen, name);
}

/* A guard is an expression of its clause, read in the dispatcher with
 * none of the clause function's per-function state: the names it binds
 * are plain copies of the parameters, borrowed, with no cells. */
static void begin_dispatch_scope(CodeGenerator* gen, ASTNode* clause) {
    gen->current_function = clause;
    gen->current_origin_module = clause->origin_module;
    clear_declared_vars(gen);
    clear_fnptr_locals(gen);
    clear_heap_string_vars(gen);
    clear_captured_string_params(gen);
    clear_try_clobbered_vars(gen);
}

/* The dispatcher's call of clause `clause`, as a statement that returns
 * what the clause function returns (or returns after it, for a set that
 * returns nothing). */
static void emit_clause_call(CodeGenerator* gen, ASTNode* clause, int returns_value) {
    fprintf(gen->output, returns_value ? "return %s(" : "{ %s(", clause_c_name(gen->program, clause));
    int npos = fn_param_count(clause);
    for (int p = 0; p < npos; p++) {
        if (p > 0) fprintf(gen->output, ", ");
        fprintf(gen->output, "_ae_arg%d", p);
    }
    if (clause->type == AST_BUILDER_FUNCTION)
        fprintf(gen->output, "%s_builder", npos > 0 ? ", " : "");
    fprintf(gen->output, returns_value ? ");\n" : "); return; }\n");
}

/* The dispatcher's test of clause `clause`: its literal and list patterns
 * against the parameters, then its guard over the names the guard reads,
 * bound from the parameters. Each is evaluated once, here; the clause
 * function does not test them again. Returns 1 when the clause matches
 * every call (no pattern, no guard), after which no clause is reached. */
static int emit_clause_dispatch(CodeGenerator* gen, ASTNode* clause, int returns_value) {
    ASTNode* guard = NULL;
    for (int i = 0; i < clause->child_count; i++) {
        ASTNode* c = clause->children[i];
        if (c && c->type == AST_GUARD_CLAUSE && c->child_count > 0) guard = c->children[0];
    }
    int npos = fn_param_count(clause);
    int has_cond = 0;
    for (int p = 0; p < npos; p++) {
        ASTNode* c = fn_param_at(clause, p);
        if (is_list_param_node(c) ||
            (c->type == AST_PATTERN_STRUCT && ast_struct_pattern_tests(c)) ||
            (c->type == AST_PATTERN_LITERAL && strcmp(c->value, "_") != 0)) has_cond = 1;
    }
    print_indent(gen);
    if (!has_cond && !guard) {
        emit_clause_call(gen, clause, returns_value);
        return 1;
    }
    if (has_cond) {
        fprintf(gen->output, "if (");
        int first_cond = 1;
        for (int p = 0; p < npos; p++) {
            ASTNode* c = fn_param_at(clause, p);
            if (c->type == AST_PATTERN_LITERAL && strcmp(c->value, "_") != 0) {
                if (!first_cond) fprintf(gen->output, " && ");
                char arg[32];
                snprintf(arg, sizeof(arg), "_ae_arg%d", p);
                emit_pattern_literal_test(gen, arg, c);
                first_cond = 0;
            } else if (is_list_param_node(c)) {
                if (!first_cond) fprintf(gen->output, " && ");
                fprintf(gen->output, "(");
                emit_list_pattern_test(gen, cg_internf("_ae_arg%d", p),
                                       fn_list_param_elem_ctype(gen, clause, p), c);
                fprintf(gen->output, ")");
                first_cond = 0;
            } else if (c->type == AST_PATTERN_STRUCT) {
                emit_struct_pattern_test(gen, cg_internf("_ae_arg%d", p), c, &first_cond);   /* #2988 */
            }
        }
        fprintf(gen->output, ") {\n");
    } else {
        fprintf(gen->output, "{\n");
    }
    indent(gen);
    if (guard) {
        /* The guard reads the clause's parameters by name: bind the ones it
         * names. It was emitted with each name replaced by its parameter,
         * which reached only a guard made of names, operators and literals:
         * a call in it (`string.length(name) > 3`) read an undeclared name. */
        begin_dispatch_scope(gen, clause);
        gen->closure_var_scope = fn_scope_name(gen->program, clause);
        for (int p = 0; p < npos; p++) {
            ASTNode* c = fn_param_at(clause, p);
            if ((c->type == AST_PATTERN_VARIABLE || c->type == AST_VARIABLE_DECLARATION) &&
                c->value && expr_mentions(guard, c->value)) {
                emit_guard_binding(gen, fn_param_type_at(gen, clause, p), c->value,
                                   cg_internf("_ae_arg%d", p));
                if (is_fnptr_type(c->node_type)) register_fnptr_local(gen, c->value, c->node_type);
            } else if (is_list_param_node(c)) {
                /* Plain copies, as the guard's other names are. */
                emit_list_pattern_bindings(gen, cg_internf("_ae_arg%d", p),
                                           fn_list_param_elem_ctype(gen, clause, p), c, guard, NULL);
            } else if (c->type == AST_PATTERN_STRUCT) {
                emit_struct_pattern_bindings(gen, cg_internf("_ae_arg%d", p), c, guard, NULL);   /* #2988 */
            }
        }
        print_indent(gen);
        fprintf(gen->output, "if (");
        generate_expression(gen, guard);
        fprintf(gen->output, ") ");
    } else {
        print_indent(gen);
    }
    emit_clause_call(gen, clause, returns_value);
    unindent(gen);
    print_line(gen, "}");
    return 0;
}

/* #2644: a function written as several clauses (`f(0) -> ...`, `f(n) when
 * n > 0 -> ...`) is a set of real functions. Each clause is emitted as a
 * static C function of its own (clause_c_name) through the single-function
 * path, so it gets everything a single function's body gets: parameter
 * promotion for a closure that mutates one, copy-on-keep, struct and
 * fixed-size array parameters, trackers, defers, contracts and the
 * uniform-heap returns of its set's ownership. The set's name is the
 * dispatcher: it tests each clause's patterns and guard in order over its
 * `_ae_argN` parameters and returns what the first matching clause's function
 * returns, passed through as it came (a clause function marks a string
 * handed through a fn pointer itself, #2586), or the no-match default of
 * the set's type. The clause bodies used to be inlined into one C function,
 * where the parts of a single body's setup each needed redoing for clauses,
 * and most were not. */
void generate_combined_function(CodeGenerator* gen, ASTNode** clauses, int clause_count) {
    if (clause_count == 0) return;
    ASTNode* first = clauses[0];
    /* The set's parameter types, found once for all its clauses (#2897). */
    ParamTypeMemo memo = { fn_def_clause_set(gen->program, first), NULL, NULL, 0 };
    ParamTypeMemo* prev_memo = g_param_memo;
    if (memo.set) g_param_memo = &memo;
    for (int i = 0; i < clause_count; i++)
        emit_function(gen, clauses[i], clause_c_name(gen->program, clauses[i]));

    codegen_maybe_emit_line(gen, first);
    codegen_note_diag_pos(first);
    codegen_note_diag_func(first->value);
    Type* result = fn_result_type(gen, first);

    // Imported clause sets get the same `static` storage class as a single
    // function, and a @c_callback one the same weak external symbol (see
    // emit_function), the symbol its first annotated clause binds (#2664);
    // the prototype agrees (generate_program).
    ASTNode* cb_def = fn_c_callback_def(gen, first);
    if (!cb_def && fn_has_internal_linkage(first)) {
        fprintf(gen->output, fn_is_inline_candidate(first) ? "static inline AETHER_MAYBE_UNUSED "
                                                           : "static AETHER_MAYBE_UNUSED ");
    } else if (cb_def) {
        fprintf(gen->output, "AETHER_WEAK_DEF ");
    } else if (lib_fn_is_local(gen, first)) {
        fprintf(gen->output, "AETHER_LIB_LOCAL ");
    }
    emit_fn_result_c_type(gen, first);
    const char* cb_sym = cb_def ? c_callback_symbol(cb_def) : NULL;
    fprintf(gen->output, " %s(", cb_sym ? cb_sym : safe_c_name(first->value));
    int npos = fn_param_count(first);
    for (int p = 0; p < npos; p++) {
        if (p > 0) fprintf(gen->output, ", ");
        /* A list pattern's position is a slice, typed by the checker
         * (settle_list_param_types, #2898). */
        Type* t = fn_param_type_at(gen, first, p);
        if (is_fnptr_type(t)) {
            emit_fnptr_decl(gen, t, cg_internf("_ae_arg%d", p));
        } else if (is_sized_array_param(t)) {
            /* #2516: a fixed-size array is passed as its first element's
             * address; the clause function copies it. */
            fprintf(gen->output, "%s _ae_arg%d[%d]", get_c_type(t->element_type), p, t->array_size);
        } else {
            generate_type(gen, t);
            fprintf(gen->output, " _ae_arg%d", p);
        }
    }
    if (first->type == AST_BUILDER_FUNCTION)
        fprintf(gen->output, "%svoid* _builder", npos > 0 ? ", " : "");
    else if (npos == 0)
        fprintf(gen->output, "void");
    fprintf(gen->output, ") {\n");
    indent(gen);

    /* A guard is emitted as an expression of its clause (emit_clause_dispatch),
     * with no promoted cells: the dispatcher's bindings are plain copies. */
    Type* prev_return_type = gen->current_func_return_type;
    ASTNode* prev_current_function = gen->current_function;
    const char* prev_closure_var_scope = gen->closure_var_scope;
    char** prev_promoted = gen->current_promoted_captures;
    int prev_promoted_count = gen->current_promoted_capture_count;
    gen->current_func_return_type = result;
    gen->current_promoted_captures = NULL;
    gen->current_promoted_capture_count = 0;
    gen->defer_count = 0;
    gen->scope_depth = 0;
    enter_scope(gen);

    int caught_all = 0;
    for (int i = 0; i < clause_count && !caught_all; i++)
        caught_all = emit_clause_dispatch(gen, clauses[i], result != NULL);

    exit_scope(gen);
    if (!caught_all && result) {
        print_indent(gen);
        fprintf(gen->output, "return ");
        emit_no_match_value(gen, first);
        fprintf(gen->output, ";\n");
    }

    gen->current_func_return_type = prev_return_type;
    gen->current_function = prev_current_function;
    gen->closure_var_scope = prev_closure_var_scope;
    gen->current_promoted_captures = prev_promoted;
    gen->current_promoted_capture_count = prev_promoted_count;
    unindent(gen);
    print_line(gen, "}");
    print_line(gen, "");
    g_param_memo = prev_memo;
    free(memo.types);
    free(memo.state);
}

/* Emit one field of an extern struct body.
 *
 * Dispatches on field->type:
 *  - AST_STRUCT_FIELD         — leaf: emits `T name;` (handles array,
 *                               bitfield, plain type cases as before).
 *  - AST_STRUCT_FIELD_UNION   — emits `union { ... } name;` with the
 *                               compound's children as its members
 *                               (recursive).
 *  - AST_STRUCT_FIELD_NESTED  — same but `struct { ... } name;`.
 *
 * The `is_last_in_parent` flag is forwarded only for the flexible-array
 * heuristic on the top-level extern struct; nested fields are never
 * the trailing slot of the outer struct from this function's perspective,
 * so the caller passes 0 for them.
 */
/* #749: emit a function-pointer struct field as `R (*name)(T1, T2)`.
 * The field name sits inside the `(*...)` declarator, so the plain
 * `<type> name` shape can't express it (get_c_type collapses an fn-ptr
 * type to "void*"). Mirrors the typed indirect-call cast in
 * codegen_expr.c so a field, the C layout, and a call through it agree.
 * Local to this TU (the fn-ptr-parameter feature has a sibling exported
 * helper; keep this one file-static to avoid a cross-PR symbol clash). */
static void emit_fnptr_struct_field(CodeGenerator* gen, Type* sig, const char* name) {
    /* #2651: the shared spelling, nested fn-pointer parameters included. */
    fputs(fnptr_c_spelling(sig, name), gen->output);
}

static void generate_extern_struct_field(CodeGenerator* gen, ASTNode* field,
                                         int is_extern, int is_last_in_parent) {
    if (!field) return;
    if (field->type == AST_STRUCT_FIELD_UNION ||
        field->type == AST_STRUCT_FIELD_NESTED) {
        print_indent(gen);
        fprintf(gen->output, "%s {\n",
                field->type == AST_STRUCT_FIELD_UNION ? "union" : "struct");
        indent(gen);
        for (int i = 0; i < field->child_count; i++) {
            generate_extern_struct_field(gen, field->children[i], is_extern, 0);
        }
        unindent(gen);
        print_indent(gen);
        fprintf(gen->output, "} %s;\n", field->value);
        return;
    }
    if (field->type != AST_STRUCT_FIELD) return;

    print_indent(gen);
    if (field->node_type && field->node_type->kind == TYPE_ARRAY) {
        const char* element_type = get_c_type(field->node_type->element_type);
        if (field->node_type->array_size > 0) {
            fprintf(gen->output, "%s %s[%d];\n", element_type, field->value, field->node_type->array_size);
        } else if (is_extern && is_last_in_parent) {
            fprintf(gen->output, "%s %s[];\n", element_type, field->value);
        } else if (is_extern) {
            fprintf(gen->output, "%s* %s;\n", element_type, field->value);
        } else {
            /* #1286: an Aether struct's `T[]` field is a slice. */
            fprintf(gen->output, "AetherSlice %s;\n", field->value);
        }
    } else if (field->bit_width > 0) {
        generate_type(gen, field->node_type);
        fprintf(gen->output, " %s : %d;\n", field->value, field->bit_width);
    } else if (field->node_type && field->node_type->kind == TYPE_FUNCTION &&
               field->node_type->is_fnptr) {
        /* #749: typed function-pointer field (a `dictType`-style vtable
         * member) — emit `R (*name)(T1,T2)`, not `void* name`. */
        emit_fnptr_struct_field(gen, field->node_type, field->value);
        fprintf(gen->output, ";\n");
    } else {
        generate_type(gen, field->node_type);
        fprintf(gen->output, " %s;\n", field->value);
    }
}

/* #3568: does field `f` of struct `sd` own what it holds: an owning type,
 * or a slice, but for an `extern struct`'s slice field, which C sees as a
 * bare pointer (generate_extern_struct_field). */
static int struct_field_owns(CodeGenerator* gen, ASTNode* sd, ASTNode* f) {
    if (!f || f->type != AST_STRUCT_FIELD) return 0;
    int is_extern = sd->annotation && (strcmp(sd->annotation, "extern") == 0 ||
                                       strcmp(sd->annotation, "extern_packed") == 0);
    if (is_extern && type_is_slice(f->node_type)) return 0;
    return own_part_owns(gen, f->node_type);
}

/* Each field of `sd` that owns, as `<lvalue>.<field>` / `<lvalue>-><field>`:
 * `op` applied to it (own_emit_part). */
static void emit_struct_fields_op(CodeGenerator* gen, ASTNode* sd, const char* lv, OwnOp op) {
    for (int i = 0; i < sd->child_count; i++) {
        ASTNode* f = sd->children[i];
        if (f && f->value && struct_field_owns(gen, sd, f))
            own_emit_part(gen, f->node_type, cg_internf("%s%s", lv, f->value), op);
    }
}

/* R2/R3 for a struct that owns (#2921): every string, closure and composite
 * field holds a reference of its own. `_aether_copy_<Name>` takes a reference to
 * every part of a copy, `_aether_drop_<Name>` releases every part and empties
 * it, `_aether_store_<Name>` stores a value the caller already took and destroys
 * the one it replaces, and `_aether_move_<Name>` hands a local's parts over
 * and empties it. The rest are those for a value a `try` body writes
 * (volatile, #2690), the unwind journal (#2923), a heap.new box (#790), an
 * array a field takes element by element (#2765) and a closure cell
 * (#2458). */
static void emit_struct_ops(CodeGenerator* gen, ASTNode* sd) {
    const char* n = sd->value;
    for (int i = 0; i < sd->child_count; i++) {
        ASTNode* f = sd->children[i];
        if (f && f->type == AST_STRUCT_FIELD) own_emit_prototypes(gen, f->node_type);
    }
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_drop_%s(%s* s) {", n, n);
    print_line(gen, "    if (!s) return;");
    emit_struct_fields_op(gen, sd, "s->", OWN_DROP);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void %s_publish(%s* s) {", n, n);
    emit_struct_fields_op(gen, sd, "s->", OWN_PUBLISH);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_heap_free_%s(%s* s) {", n, n);
    print_line(gen, "    if (!s) return;");
    print_line(gen, "    _aether_drop_%s(s);", n);
    print_line(gen, "    free(s);");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_store_%s(%s* dst, %s src) {", n, n, n);
    print_line(gen, "    %s old = *dst;", n);
    print_line(gen, "    *dst = src;");
    print_line(gen, "    _aether_drop_%s(&old);", n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_vdrop_%s(%s volatile* s) {", n, n);
    print_line(gen, "    %s _ae_v = *s; _aether_drop_%s(&_ae_v); *s = _ae_v;", n, n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_udrop_%s(const void* p) {", n);
    print_line(gen, "    _aether_vdrop_%s((%s volatile*)p);", n, n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_vstore_%s(%s volatile* dst, %s src) {", n, n, n);
    print_line(gen, "    %s _ae_v = *dst; _aether_store_%s(&_ae_v, src); *dst = _ae_v;", n, n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED %s _aether_copy_%s(%s src) {", n, n, n);
    emit_struct_fields_op(gen, sd, "src.", OWN_RETAIN);
    print_line(gen, "    return src;");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_dup_each_%s(%s* into, %s const volatile* src, int n) {",
               n, n, n);
    print_line(gen, "    for (int _ae_g_k = 0; _ae_g_k < n; _ae_g_k++) into[_ae_g_k] = _aether_copy_%s(src[_ae_g_k]);", n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED %s _aether_move_%s(%s* s) {", n, n, n);
    print_line(gen, "    %s v = *s;", n);
    emit_struct_fields_op(gen, sd, "s->", OWN_ZERO);
    print_line(gen, "    return v;");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED %s _aether_volatile_move_%s(%s volatile* s) {", n, n, n);
    print_line(gen, "    %s v = *s; %s w = v; (void)_aether_move_%s(&w); *s = w; return v;", n, n, n);
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_cell_drop_%s(const void* cell) {", n);
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (_aether_cell_last(h)) { _aether_drop_%s((%s*)(void*)cell); free(h); }", n, n);
    print_line(gen, "}");
}

/* #4018: a message's value struct is laid out by the message's own typedef
 * (emit_message_definition), which calls this after it for the struct's
 * copy, drop, store and move, when the message owns a field. */
void generate_message_value_struct_ops(CodeGenerator* gen, ASTNode* sd) {
    if (ast_is_message_value_struct(sd) && struct_owns_heap_strings(gen, sd))
        emit_struct_ops(gen, sd);
}

void generate_struct_definition(CodeGenerator* gen, ASTNode* struct_def) {
    if (!struct_def || struct_def->type != AST_STRUCT_DEFINITION) return;
    /* #4018: no body of its own; see generate_message_value_struct_ops. */
    if (ast_is_message_value_struct(struct_def)) return;

    /* `extern type Name` — an opaque, header-defined C type.  Its
     * complete emission is the incomplete forward typedef
     * `typedef struct Name Name;` that the forward-typedef hoist pass
     * already emits for every struct definition.  Emitting nothing
     * more here is deliberate: an opaque type has no body, `Name*` is
     * a usable pointer, and field access stays a compile error.
     * Matches a C header's own `typedef struct Name Name;` exactly.
     * See redis-porting-language-gaps.md "P0: Typed And Qualified C
     * Pointers". */
    if (struct_def->annotation &&
        strcmp(struct_def->annotation, "extern_opaque") == 0) {
        return;
    }

    /* `extern struct ... @c_import` — the struct's layout is imported
     * from a C header, not emitted by Aether.  Emit nothing: no body,
     * no typedef.  The included header is the sole source of truth
     * for size, layout and padding; field access still typechecks
     * because the AST_STRUCT_DEFINITION node carries the declared
     * fields.  See redis-porting-language-gaps.md "P0: Header-Defined
     * C Struct Interop". */
    if (aether_is_c_import_annotation(struct_def->annotation)) {
        return;
    }

    /* `extern struct` (annotation="extern") gets two opt-in C
     * spellings that don't apply to regular Aether structs:
     *  - bit-width annotations on integer fields emit C bitfields
     *  - a trailing array field with no explicit size emits a C
     *    flexible-array `T name[];` instead of the pointer-shaped
     *    `T* name;` an Aether-managed dynamic array would use. */
    int is_extern = struct_def->annotation &&
                    (strcmp(struct_def->annotation, "extern") == 0 ||
                     strcmp(struct_def->annotation, "extern_packed") == 0);

    /* #747: `@packed` emits the C body with __attribute__((packed)) so
     * the layout has no inter-field padding — the sdshdr8/16/32/64 shape
     * a port needs to overlay a packed C struct. The attribute goes
     * between `struct` and the tag (GCC/Clang spelling) so it applies to
     * the type. */
    int is_packed = struct_def->annotation &&
                    strcmp(struct_def->annotation, "extern_packed") == 0;

    /* #2820: an optional field embeds its `ae_opt_<T>` by value, so the
     * typedef is declared ahead of the struct; the program-wide pass
     * (collect_optional_typedefs) runs after every struct body. */
    for (int i = 0; i < struct_def->child_count; i++) {
        ASTNode* field = struct_def->children[i];
        if (field && field->type == AST_STRUCT_FIELD && field->node_type &&
            field->node_type->kind == TYPE_OPTIONAL)
            ensure_optional_typedef(gen, field->node_type);
    }

    /* Generate C struct. #2799: a compiler without GNU attributes (cl.exe
     * refused `__attribute__`, C2054) packs the same layout with `#pragma
     * pack`, which every one of them has. */
    if (is_packed) {
        print_line(gen, "#if AETHER_GCC_COMPAT");
        print_line(gen, "typedef struct __attribute__((packed)) %s {", struct_def->value);
        print_line(gen, "#else");
        print_line(gen, "#pragma pack(push, 1)");
        print_line(gen, "typedef struct %s {", struct_def->value);
        print_line(gen, "#endif");
    } else {
        print_line(gen, "typedef struct %s {", struct_def->value);
    }
    indent(gen);

    int fields = 0;
    for (int i = 0; i < struct_def->child_count; i++) {
        ASTNode* field = struct_def->children[i];
        int is_last = (i == struct_def->child_count - 1);
        if (field->type == AST_STRUCT_FIELD ||
            field->type == AST_STRUCT_FIELD_UNION ||
            field->type == AST_STRUCT_FIELD_NESTED) {
            generate_extern_struct_field(gen, field, is_extern, is_last);
            fields++;
        }
    }
    /* #2799: a struct with no fields is GNU C; ISO C requires a member
     * (cl.exe, C2016), so another compiler gets a byte (see _AE_ZERO_INIT). */
    if (fields == 0) {
        print_line(gen, "#if !AETHER_GCC_COMPAT");
        print_line(gen, "char _ae_no_fields;");
        print_line(gen, "#endif");
    }

    unindent(gen);
    print_line(gen, "} %s;", struct_def->value);
    if (is_packed) {
        print_line(gen, "#if !AETHER_GCC_COMPAT");
        print_line(gen, "#pragma pack(pop)");
        print_line(gen, "#endif");
    }

    if (struct_owns_heap_strings(gen, struct_def)) emit_struct_ops(gen, struct_def);
    print_line(gen, "");
}

/* The struct type a field holds by value, directly or (#2525) as the
 * element of a fixed-size array (`slots: Holder[2]`, whose length goes to
 * `*len`; 0 for a direct field); NULL for anything else. */
static Type* field_value_struct_type(ASTNode* field, int* len) {
    if (!field || field->type != AST_STRUCT_FIELD || !field->node_type) return NULL;
    Type* t = field->node_type;
    *len = 0;
    if (t->kind == TYPE_ARRAY && t->array_size > 0 && t->element_type) {
        *len = t->array_size;
        t = t->element_type;
    }
    if (t->kind != TYPE_STRUCT || !t->struct_name || aether_is_c_import_struct(t->struct_name)) return NULL;
    return t;
}

ASTNode* owning_struct_field_def_n(CodeGenerator* gen, ASTNode* field, int* len) {
    int n = 0;
    Type* t = gen && gen->program ? field_value_struct_type(field, &n) : NULL;
    if (!t) return NULL;
    ASTNode* def = find_struct_definition_by_name(gen->program, t->struct_name);
    if (!def || !struct_owns_heap_strings(gen, def)) return NULL;
    if (len) *len = n;
    return def;
}

ASTNode* owning_struct_field_def(CodeGenerator* gen, ASTNode* field) {
    int n = 0;
    ASTNode* def = owning_struct_field_def_n(gen, field, &n);
    return n == 0 ? def : NULL;
}

/* A struct owns when a field's type does (own_type_owns): a string, a
 * closure, or a struct, tuple, optional or fixed-size array holding one. A
 * header-defined struct's fields borrow, as a C struct's do. A struct
 * cannot hold itself by value; the bound only stops a malformed program
 * from recursing forever. */
int struct_owns_heap_strings(CodeGenerator* gen, ASTNode* struct_def) {
    static int depth = 0;
    if (!struct_def || struct_def->type != AST_STRUCT_DEFINITION || depth > 32 ||
        aether_is_c_import_annotation(struct_def->annotation)) return 0;
    int owns = 0;
    depth++;
    for (int i = 0; i < struct_def->child_count && !owns; i++) {
        ASTNode* f = struct_def->children[i];
        owns = struct_field_owns(gen, struct_def, f);
    }
    depth--;
    return owns;
}

int struct_field_is_closure(ASTNode* field) {
    return field && field->type == AST_STRUCT_FIELD && field->node_type &&
           field->node_type->kind == TYPE_FUNCTION && !field->node_type->is_fnptr;
}

/* #2528: a fixed-size array field whose elements the struct owns: 1 for
 * `string[N]` (every element a heap copy of its own, as a string array cell
 * holds them, #2474), 2 for `fn[N]` (a reference per element); 0 otherwise.
 * The length goes to `*len`. */
int struct_field_owned_array(ASTNode* field, int* len) {
    if (!field || field->type != AST_STRUCT_FIELD || !field->node_type) return 0;
    Type* t = field->node_type;
    if (t->kind != TYPE_ARRAY || t->array_size <= 0 || !t->element_type) return 0;
    Type* e = t->element_type;
    if (len) *len = t->array_size;
    if (e->kind == TYPE_STRING) return 1;
    if (e->kind == TYPE_FUNCTION && !e->is_fnptr) return 2;
    return 0;
}


/* Lookup helper: find an AST_STRUCT_DEFINITION by struct name in
 * the program AST. Returns NULL if not found. Used by the codegen
 * site to decide whether a local-struct declaration needs the
 * destructor-defer push. */
ASTNode* find_struct_definition_by_name(ASTNode* program, const char* name) {
    if (!program || !name) return NULL;
    return strmap_get(&program_index(program)->structs, name);
}

/* The AST_SUM_TYPE_DEF named `name` in the program (its children name the
 * variant structs), or NULL. */
ASTNode* find_sum_definition_by_name(ASTNode* program, const char* name) {
    if (!program || !name) return NULL;
    return strmap_get(&program_index(program)->sums, name);
}
