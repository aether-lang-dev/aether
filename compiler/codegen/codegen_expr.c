#include "../analysis/quote.h"
#include "../analysis/hoist.h"
#include "../analysis/missing_return.h"
#include "../analysis/contract_eval.h"
#include "codegen_internal.h"
#include "../analysis/return_from.h"
#include "../analysis/actor_reply.h"   /* what an ask reads (#4295) */
#include "../analysis/sandbox_trust.h"
#include "../analysis/slice_own.h"
#include "../analysis/typechecker.h"
#include "../aether_defines.h"
#include "../aether_error.h"
#include "../../std/string/aether_string_abi.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>

/* Argument-temp lifetime management for nested heap-returning calls.
 *
 * A call like `combine(heap_value(), heap_value())` produces two
 * anonymous heap temporaries (the two `heap_value()` results) that
 * flow into `combine` and have nowhere to be reclaimed — pre-fix
 * this is a leak per call. The mechanism here hoists each heap-
 * returning function-call appearing in argument position into a
 * named temporary, calls the parent with the temporaries, and
 * frees them after the parent call returns. A sequence of temporaries
 * (TempSeq, #2765), so the call still composes in any expression
 * context: a comma expression, the temporaries declared ahead of the
 * statement.
 *
 * Generated shape (parent returns non-void):
 *
 *     (_ae_ad_0 = (char*)(heap_value()),
 *      _ae_ad_1 = (char*)(heap_value()),
 *      _ad_r2 = combine(_ae_ad_0, _ae_ad_1),
 *      aether_heap_str_free(_ae_ad_0),
 *      aether_heap_str_free(_ae_ad_1),
 *      _ad_r2)
 *
 * The substitution registry below is consulted at the very top of
 * generate_expression: when an AST_FUNCTION_CALL node has been
 * hoisted, its emission becomes the bare temp name instead of a
 * fresh call. Stack-disciplined — nested wraps push new entries and
 * pop them when their parent-call emission completes.
 *
 * Module-local static state: the codegen runs single-threaded per
 * process and `generate_expression` is the sole entry point. */
typedef struct ArgDrainSub {
    ASTNode* node;
    char*    name;
    int      held;   /* the temporary releases the slice it holds (order_held) */
} ArgDrainSub;

static ArgDrainSub* g_arg_drain_subs = NULL;
static int g_arg_drain_count = 0;
static int g_arg_drain_cap   = 0;
static int g_arg_drain_counter = 0;

/* #1417: unique ids for the *StringSeq literal fold temps. */
static int g_seq_lit_counter = 0;

/* A scalar kind that splats across a lane value's lanes. */
int is_scalar_splat_kind(TypeKind kind) {
    return kind == TYPE_INT || kind == TYPE_INT64 || kind == TYPE_UINT64 ||
           kind == TYPE_UINT32 || kind == TYPE_UINT16 || kind == TYPE_UINT8 ||
           kind == TYPE_BYTE || kind == TYPE_FLOAT || kind == TYPE_FLOAT32;
}

/* The C element type of a 16-byte lane vector, which C's own operators apply
 * to (f32x4, f64x2, i32x4, i64x2, i16x8), NULL for anything else. f32x8 /
 * i32x8 go through their _ae_*_ helpers, which take a splat of their own. */
const char* lane_element_c_type(TypeKind kind) {
    switch (kind) {
        case TYPE_F32X4: return "float";
        case TYPE_F64X2: return "double";
        case TYPE_I32X4: return "int32_t";
        case TYPE_I64X2: return "int64_t";
        case TYPE_I16X8: return "int16_t";
        default: return NULL;
    }
}

static int order_held(const ASTNode* node);

static const char* arg_drain_lookup(ASTNode* node) {
    if (!node) return NULL;
    for (int i = g_arg_drain_count - 1; i >= 0; i--) {
        if (g_arg_drain_subs[i].node == node) return g_arg_drain_subs[i].name;
    }
    return NULL;
}

/* #2478: operands evaluated into temps ahead of the construct that uses
 * them (emit_in_operand_order). generate_expression emits the temp for any
 * node bound here, of any type, so every emitter of the construct reads it.
 * Kept apart from the drain registry: a heap argument hoisted for order is
 * still drained (freed) by its call, which only skips arguments it finds
 * bound in its own registry. */
static ArgDrainSub* g_order_subs = NULL;
static int g_order_count = 0;
static int g_order_cap = 0;
static int g_order_counter = 0;
static ASTNode* g_order_emitting = NULL;

/* The field reads evaluated ahead of the call that takes them, a free or a
 * keep (order_hoist_handoff, ctl_hoist_operand): their temporary owns the
 * string from the read on, and `carrier` is the defer that frees it on an
 * exit taken before `call` runs (push_handover_exit_free), dropped once
 * the call is written. An entry lives as long as the binding at `order_at`
 * does. */
typedef struct {
    ASTNode* node;
    ASTNode* call;
    ASTNode* carrier;
    int order_at;
    int taken;   /* STRING_FIELD_TAKEN: the release stays until the scope exits */
} OrderHandover;
static OrderHandover* g_handovers = NULL;
static int g_handover_count = 0;
static int g_handover_cap = 0;
static const ASTNode* g_handover_call_emitting = NULL;
static CodeGenerator* g_handover_gen = NULL;   /* whose defer stack the entries' carriers are on */

/* Is `call` the call of a field read evaluated ahead whose exit free is
 * still on the defer stack? */
static int order_handover_pending(const ASTNode* call) {
    for (int i = g_handover_count - 1; call && i >= 0; i--)
        if (g_handovers[i].call == call && g_handovers[i].carrier) return 1;
    return 0;
}

/* `call` is written: the strings it takes are its own from here on, so
 * the exit frees of the fields read ahead for it are dropped. */
static void order_handover_done(CodeGenerator* gen, const ASTNode* call) {
    for (int i = 0; i < g_handover_count; i++) {
        if (g_handovers[i].call != call || !g_handovers[i].carrier) continue;
        if (!g_handovers[i].taken) drop_defer(gen, g_handovers[i].carrier);
        g_handovers[i].carrier = NULL;
    }
}

/* Is the argument `node` evaluated ahead into a temporary that holds its
 * slice and releases it (ctl_hoist_slice)? */
static int order_held(const ASTNode* node) {
    for (int i = g_order_count - 1; i >= 0; i--)
        if (g_order_subs[i].node == node) return g_order_subs[i].held;
    return 0;
}

static const char* order_lookup(ASTNode* node) {
    for (int i = g_order_count - 1; i >= 0; i--) {
        if (g_order_subs[i].node == node) return g_order_subs[i].name;
    }
    return NULL;
}

/* A bare reference to a top-level Aether function, as opposed to a closure or
 * an fn-typed variable. Its address is a real C symbol, which is the only thing
 * a C function-pointer field can hold. */
/* Is `name` a parameter of the function currently being emitted?
 *
 * Parameters are AST_PATTERN_VARIABLE children of the AST_FUNCTION_DEFINITION,
 * ahead of its BLOCK. Closures carry AST_CLOSURE_PARAM instead, so both are
 * accepted; a closure's own parameters shadow just as a function's do. */
static int name_is_enclosing_param(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->current_function || !name) return 0;
    ASTNode* fn = gen->current_function;
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode* c = fn->children[i];
        if (!c) continue;
        if (c->type == AST_BLOCK) break;   /* params precede the body */
        if ((c->type == AST_PATTERN_VARIABLE || c->type == AST_CLOSURE_PARAM) &&
            c->value && strcmp(c->value, name) == 0) return 1;
    }
    return 0;
}

/* #datastar-10: does `name` come from `<name> = <expr> as *Struct` in the
 * function being emitted?
 *
 * Member access decides `->` vs `.` from the base's node_type. That type is
 * resolved for a `*T` PARAMETER, and for a cast local in ordinary statement
 * position -- but a cast local used inside a STRUCT LITERAL initialiser
 * arrives with TYPE_UNKNOWN, so the pointer deref silently lowered to `.` and
 * gcc rejected the generated C ("'c' is a pointer; did you mean to use '->'?").
 * The Aether source is valid and the error names C the user never wrote.
 *
 * Recovering the declaration here keeps the fix at the point of use and cannot
 * change any case that already had a resolved type: this is consulted ONLY on
 * the fallback path, after every typed branch has declined. */
static int name_is_ptr_struct_cast_local(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->current_function || !name) return 0;
    ASTNode* fn = gen->current_function;
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode* blk = fn->children[i];
        if (!blk || blk->type != AST_BLOCK) continue;
        for (int j = 0; j < blk->child_count; j++) {
            ASTNode* st = blk->children[j];
            if (!st) continue;
            /* `c = p as *Config` parses as a declaration or an assignment
             * depending on context; accept both shapes. */
            ASTNode* rhs = NULL;
            if (st->type == AST_VARIABLE_DECLARATION && st->value &&
                !strcmp(st->value, name) && st->child_count > 0) {
                rhs = st->children[0];
            } else if (st->type == AST_ASSIGNMENT && st->child_count >= 2 &&
                       st->children[0] && st->children[0]->type == AST_IDENTIFIER &&
                       st->children[0]->value && !strcmp(st->children[0]->value, name)) {
                rhs = st->children[1];
            }
            if (rhs && rhs->type == AST_PTR_AS_STRUCT_CAST) return 1;
        }
    }
    return 0;
}

static ASTNode* bare_top_level_fn(CodeGenerator* gen, ASTNode* node) {
    if (!gen || !gen->program || !node ||
        node->type != AST_IDENTIFIER || !node->value) return NULL;
    /* #1657: a LOCAL BINDING WINS. This function asks "is there a top-level
     * function with this name?", and after module merging that program
     * contains every module's functions — including non-exported ones from a
     * CONSUMING module. So a library function's parameter `on_press` matched
     * an app's unrelated module-level `on_press`, and the call site emitted a
     * bare-fn adapter for the app's function in place of the caller's
     * closure, discarding .env with it. Silent: the C is well-formed, the
     * call returns, and nothing happens.
     *
     * A parameter is the innermost binding there is, so nothing outside the
     * function may be reachable under that name. Checking the enclosing
     * function's own parameters is the scope rule this was missing; the
     * declared-locals list is consulted too, so a local `on_press = ...`
     * shadows equally.
     *
     * Same family as #1606, which fixed the closure-parameter case in the
     * module renamer. This is the codegen half, and an ordinary function
     * parameter shadowed from a DIFFERENT module, which survived that fix. */
    if (name_is_enclosing_param(gen, node->value) ||
        is_var_declared(gen, node->value)) return NULL;
    return find_function_definition_by_name(gen->program, node->value);
}

/* #2890: a closure stored into a `ptr` slot (a struct field, a module
 * global, a message field) is boxed, as one given to a `ptr` parameter
 * is: the slot holds `_aether_box_closure(...)`, which unbox_closure gives
 * back. The box is a holder like a `fn` field (#2525) and keeps a
 * reference of its own to the env, taken as emit_closure_take takes one.
 * A bare top-level function (a `@c_callback` one among them) is no
 * closure: in a `ptr` slot it stays the raw code address C calls through
 * (`qsort(buf, n, sz, s.cmp)`), as docs/memory-management.md states and
 * unbox_closure's panic says; box_closure or an `fn` parameter boxes one.
 * Emits the boxed closure or the function's address and returns 1 when
 * `v` is either (fn_value_into_ptr), else emits nothing and returns
 * 0, and the caller emits the value as it is. Every `ptr` store goes
 * through here, so none of them hands C an `_AeClosure` where it expects a
 * `void*`, nor a box where it expects code. */
int fn_value_into_ptr(CodeGenerator* gen, ASTNode* v) {
    Type* t = v ? v->node_type : NULL;
    return (t && t->kind == TYPE_FUNCTION && !t->is_fnptr) || bare_top_level_fn(gen, v) != NULL;
}

int emit_closure_into_ptr(CodeGenerator* gen, ASTNode* v) {
    if (!fn_value_into_ptr(gen, v)) return 0;
    if (bare_top_level_fn(gen, v)) {
        /* The address the function is called at: its `@c_callback`
         * symbol, else its C name, as `f as fn(...)` spells it. An
         * identifier marked as a function value would be wrapped in a
         * closure struct by generate_expression. */
        const char* cb = lookup_c_callback_symbol(gen, v->value);
        fprintf(gen->output, "%s", cb ? cb : safe_c_name(v->value));
        return 1;
    }
    fprintf(gen->output, "_aether_box_closure(");
    emit_closure_take(gen, v);
    fprintf(gen->output, ")");
    return 1;
}

/* #1240: is `macc` a field of a C-owned struct (`extern struct`, with or
 * without @c_import / @packed)?
 *
 * It decides what may be stored in a function-pointer field. C reads those
 * fields and calls through them itself, so the field has to hold the
 * function's real address; the `_AeClosure` box used for Aether-owned callback
 * fields is a heap pointer, and C jumping to it faults on the first callback
 * with no diagnostic anywhere upstream. */
static int member_field_is_c_owned(CodeGenerator* gen, ASTNode* macc) {
    if (!gen || !gen->program || !macc ||
        macc->type != AST_MEMBER_ACCESS || macc->child_count < 1) return 0;
    Type* rt = macc->children[0] ? macc->children[0]->node_type : NULL;
    const char* sname = NULL;
    if (rt && rt->kind == TYPE_STRUCT) {
        sname = rt->struct_name;
    } else if (rt && rt->kind == TYPE_PTR && rt->element_type &&
               rt->element_type->kind == TYPE_STRUCT) {
        sname = rt->element_type->struct_name;
    }
    if (!sname) return 0;
    for (int i = 0; i < gen->program->child_count; i++) {
        ASTNode* sd = gen->program->children[i];
        if (sd && sd->type == AST_STRUCT_DEFINITION && sd->value &&
            strcmp(sd->value, sname) == 0) {
            return sd->annotation && strncmp(sd->annotation, "extern", 6) == 0;
        }
    }
    return 0;
}

/* Mint a unique temp name without registering it. The caller uses
 * this name for the temp's C declaration, then later registers the
 * substitution via arg_drain_bind. Splitting these lets the caller
 * reserve names BEFORE recursing into generate_expression (which
 * may itself mint inner temps and would otherwise collide). */
static char* arg_drain_mint_name(void) {
    char buf[64];
    snprintf(buf, sizeof(buf), "_ae_ad_%d", g_arg_drain_counter++);
    return strdup(buf);
}

/* Bind a pre-minted temp name to an AST node. The substitution
 * lasts until arg_drain_truncate trims the registry back. */
static void arg_drain_bind(ASTNode* node, char* name) {
    if (g_arg_drain_count >= g_arg_drain_cap) {
        int new_cap = g_arg_drain_cap ? g_arg_drain_cap * 2 : 8;
        ArgDrainSub* bigger = (ArgDrainSub*)realloc(g_arg_drain_subs,
                                                    sizeof(ArgDrainSub) * (size_t)new_cap);
        /* CRITICAL: this used to free `name` and return. The caller in
         * emit_closure_env_drained_call keeps using that pointer to emit the
         * env teardown, so the failure path handed it freed memory. Returning
         * without binding is not recoverable either: the substitution never
         * happens and the call is emitted against a temp that was never
         * declared. Fail the way add_child does for the same situation. */
        if (!bigger) {
            fprintf(stderr, "Fatal: out of memory binding a call argument\n");
            exit(1);
        }
        g_arg_drain_subs = bigger;
        g_arg_drain_cap  = new_cap;
    }
    g_arg_drain_subs[g_arg_drain_count].node = node;
    g_arg_drain_subs[g_arg_drain_count].name = name;
    g_arg_drain_subs[g_arg_drain_count].held = 0;
    g_arg_drain_count++;
}

static void arg_drain_truncate(int target_count) {
    while (g_arg_drain_count > target_count) {
        g_arg_drain_count--;
        free(g_arg_drain_subs[g_arg_drain_count].name);
        g_arg_drain_subs[g_arg_drain_count].name = NULL;
        g_arg_drain_subs[g_arg_drain_count].node = NULL;
    }
}

/* One call's argument-temp wrap (see ArgDrainSub above): which arguments
 * are hoisted into `_ae_ad_N` temps and freed after the call, and what the
 * wrap yields. A named call and a closure call (`call(f, ...)`, `f(...)` on
 * a closure local) share it; the closure call used to pass a heap-string
 * argument straight through, so nothing freed it (#2493).
 *
 * As many hoisted arguments as the call has (#3574): 16 slots left the
 * fresh arguments past the 16th unhoisted, and nothing freed them. The
 * arrays start in the wrap's own ARG_DRAIN_INLINE slots and move to the
 * heap past them (arg_drain_room); arg_drain_close gives those back. */
#define ARG_DRAIN_INLINE 16
typedef struct ArgDrainWrap {
    int saved_count;    /* registry depth to truncate back to */
    int count;          /* hoisted arguments */
    int cap;            /* slots in each array below */
    int* idx;           /* their child indices in the call node */
    int* closure;       /* 1 = an owned closure (#2507), released through its env;
                         * 2 = a closure cell's value, held for the call (#2755):
                         * retained into the temp, released the same way;
                         * 3 = a slice that owns its buffer (#3549), dropped
                         * through drop[] */
    const char** drop;  /* a slice's release (aether_slice_release_at, #3568) */
    int* scoped;        /* 1 = lives to its scope's exit: the call returns a view, which
                         * may point into it (call_returns_view) */
    int* held;          /* 1 = a string read from a place the callee can rewrite, taken
                         * for the call (string_arg_held) */
    int* taken;         /* 1 = an `if` giving a fresh string or closure, taken branch by
                         * branch (branch_value_has_fresh, #3006) */
    int idx_in[ARG_DRAIN_INLINE], closure_in[ARG_DRAIN_INLINE], scoped_in[ARG_DRAIN_INLINE],
        held_in[ARG_DRAIN_INLINE], taken_in[ARG_DRAIN_INLINE];
    const char* drop_in[ARG_DRAIN_INLINE];
    int have_value;     /* the call yields a value: of C type ret_ct, or
                         * when that is NULL, of type ret_type */
    const char* ret_ct;
    Type* ret_type;
    int discarded;      /* the value is discarded at statement level */
    TempSeq seq;        /* the temporaries (#2765) */
    const char* r;      /* the call's value, when it has one */
} ArgDrainWrap;

/* R3: a call borrows its arguments, and a callee that keeps or returns one
 * takes a reference of its own, so a fresh argument is the caller's to free
 * after the call. Not when the call takes it over: an `@retain` extern
 * parameter (R4) or a function that frees its argument. */
static int arg_taken_by_call(CodeGenerator* gen, const char* func_name, int ai) {
    return func_name && (is_retain_extern_param(gen, func_name, ai) ||
                         call_frees_arg(gen, codegen_normalise_callee(func_name)));
}

/* How a call's arguments are chosen for its temporaries (arg_drain_select).
 * The rule is the same for every callee (R3: a fresh value given to a
 * parameter that borrows is the caller's, released after the call); what
 * differs is what the callee can do while it runs. An Aether function, a
 * closure or a typed function pointer may store into a place the argument
 * was read from, so such a read is held for the call. A builtin lowered by
 * name is C, and C rewrites no Aether place (a call into C is left alone,
 * docs/design/ownership-model.md). A comparison borrows its operands as a
 * call does; only its string operands are chosen, since a closure or an
 * optional operand is read by the comparison's own temporary, which gives
 * it back once it is read. */
typedef enum {
    ARG_SEL_CALL,
    ARG_SEL_BUILTIN,
    ARG_SEL_OPERATOR
} ArgSelMode;

/* Is `call` a builtin the by-name chain of generate_expression lowers, at
 * its argument count (the typechecker's table of them, the slice ownership
 * intrinsics, `make` and the builtin `append`)? */
static int call_is_builtin(CodeGenerator* gen, ASTNode* call) {
    const char* fn = call ? call->value : NULL;
    if (!fn) return 0;
    if (strncmp(fn, "__slice_", 8) == 0) return 1;
    if (strcmp(fn, "make") == 0 && call->node_type && call->node_type->kind == TYPE_ARRAY) return 1;
    if (strcmp(fn, "append") == 0 && call->child_count == 2 && type_is_slice(call->node_type) &&
        !find_function_definition_by_name(gen->program, "append")) return 1;
    if (strcmp(fn, "atoi") == 0)
        return call->child_count == 1 && !find_function_definition_by_name(gen->program, "atoi");
    return is_builtin_call_name(fn, call->child_count);
}

/* #3549: does the builtin `fn` take argument `ai` of `call` over? Every
 * other argument of a builtin is borrowed for the call (R3). The frees end
 * the value's life; `isolate`, `consume` and `select` are the identity, so
 * their value is the argument; `box_closure`, `lazy`, `ref` and `ref_set`
 * keep it in the box, thunk or cell they make; `append` and the slice
 * ownership intrinsics move a slice and store a value. An interpolation
 * that is print's or println's only argument is written straight to the
 * stream: it makes no string, so there is no temporary to give back. */
static int builtin_takes_arg(const char* fn, ASTNode* call, int ai) {
    static const char* const takers[] = {
        "isolate", "consume", "select", "release", "free", "string_free", "string_release",
        "string_seq_free", "ref", "ref_free", "lazy", "thunk_free", "box_closure",
        "release_closure", "append", NULL
    };
    if (!fn || strncmp(fn, "__slice_", 8) == 0) return 1;
    if (strcmp(fn, "ref_set") == 0) return ai == 1;
    for (int i = 0; takers[i]; i++)
        if (strcmp(fn, takers[i]) == 0) return 1;
    if ((strcmp(fn, "print") == 0 || strcmp(fn, "println") == 0) && call->child_count == 1 &&
        call->children[0] && call->children[0]->type == AST_STRING_INTERP)
        return 1;
    return 0;
}

static int container_store_value_index(CodeGenerator* gen, ASTNode* call);

/* Is argument `ai` of `call` (to `func_name`) given to a parameter that
 * borrows it? Not when the callee takes it over (arg_taken_by_call, a
 * builtin's own, builtin_takes_arg), and not the value a container store
 * puts into its container (`store_idx`, container_store_value_index),
 * which adopts a fresh string and takes a reference of its own to a
 * closure (emit_closure_container_store). */
static int call_arg_borrowed(CodeGenerator* gen, ASTNode* call, const char* func_name, int ai,
                             ArgSelMode mode, int store_idx) {
    if (mode == ARG_SEL_OPERATOR) return 1;
    if (mode == ARG_SEL_BUILTIN) return !builtin_takes_arg(func_name, call, ai);
    return ai != store_idx && !arg_taken_by_call(gen, func_name, ai);
}

/* #2519: does a call to user function `func_name` yield a value in C? 1 yes,
 * its C type then in `*ct`, 0 no (a void function), -1 not known (no visible
 * definition). The rule the signature is emitted by (fn_result_type): the
 * declared type, else `int` when the body returns a value, else void,
 * decided over every clause of a set (#2645). */
static int callee_result_shape(CodeGenerator* gen, const char* func_name, const char** ct) {
    if (!callee_has_visible_body(gen, func_name)) return -1;
    const char* fn = codegen_normalise_callee(func_name);
    const DefClauses* dc = program_index_clauses(gen->program, fn);
    if (!dc || dc->count < 1 || !dc->nodes[0]) return -1;
    Type* t = fn_result_type(gen, dc->nodes[0]);
    if (!t) return 0;
    *ct = get_c_type(t);
    return 1;
}

/* #2507: is the owned closure at child `ai` of call `expr` released once the
 * call returns? Yes (R3), unless the call takes it over (arg_taken_by_call)
 * or a `ptr` parameter that keeps it is given its box. A function taking a
 * builder's `_ctx` first is called with it, or without it (injected, its
 * parameters then one position on); named and DSL trailing arguments
 * shift the positions in ways the call does not show, so those calls leave
 * it to the box or the builder. */
/* #3034: is parameter `pi` of the Aether function `fdef` a closure (a `fn`
 * type that is no C function pointer)? */
static int param_at_is_closure(ASTNode* fdef, int pi) {
    for (int i = 0, k = 0; fdef && i < fdef->child_count; i++) {
        ASTNode* p = fdef->children[i];
        if (!p || p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK ||
            p->type == AST_REQUIRES_CLAUSE || p->type == AST_ENSURES_CLAUSE) continue;
        if (k++ == pi)
            return p->node_type && p->node_type->kind == TYPE_FUNCTION && !p->node_type->is_fnptr;
    }
    return 0;
}

static int owned_closure_arg_drainable(CodeGenerator* gen, ASTNode* expr, const char* func_name,
                                       int ai) {
    if (!func_name) {
        /* #3035: a call through a value, `call(f, ...)`: f's type says
         * which `ptr` parameter keeps the box it is given or hands it to the
         * result (#2980), and that box holds the closure's reference. */
        ASTNode* f = expr->value && !strcmp(expr->value, "call") && expr->child_count > 0
                         ? expr->children[0] : NULL;
        Type* ft = f ? f->node_type : NULL;
        return !(ft && ft->kind == TYPE_FUNCTION && ai >= 1 &&
                 fn_type_param_mode(ft, ai - 1) != FN_MODE_BORROWED);
    }
    for (int i = 0; i < expr->child_count; i++) {
        ASTNode* a = expr->children[i];
        if (a && (a->type == AST_NAMED_ARG ||
                  (a->type == AST_CLOSURE && a->value && strcmp(a->value, "trailing") == 0))) return 0;
    }
    const char* fn = codegen_normalise_callee(func_name);
    ASTNode* fdef = find_function_definition_by_name(gen->program, fn);
    int pi = ai;
    if (fdef && fdef->child_count > 0 && fdef->children[0] && fdef->children[0]->value &&
        strcmp(fdef->children[0]->value, "_ctx") == 0) {
        int np = fn_param_count(fdef);
        if (expr->child_count == np - 1) pi = ai + 1;
        else if (expr->child_count != np) return 0;
    }
    /* #3034: an Aether function's `@keep fn` parameter is a closure the
     * callee stores, which its store retains (R3): the call borrows the
     * closure as any call does, and the caller releases a fresh one after
     * it. Only a keeping `ptr` parameter (given a box of its own) or C's
     * `@retain` takes the reference the closure was made with. */
    if (fdef && param_at_is_closure(fdef, pi)) return !arg_taken_by_call(gen, func_name, pi);
    return !arg_taken_by_call(gen, func_name, pi) && !call_param_keeps(gen, func_name, pi);
}

/* Pick the arguments of `expr` (from child `first_arg` on) to hoist. The
 * caller has set have_value, ret_ct and discarded. A VOID parent (e.g. an
 * assert-style helper `check(label, string.from_long(n), want)`) yields no
 * value, but its heap-returning inline args still leak: they are drained
 * by a wrap that yields void, `(t = ..., call(...), free(t))`, valid
 * wherever a void call appears. A value of unknown type is
 * drained only when it is discarded at the statement level, where the wrap
 * yields void and is safe regardless of the declared type. Args that are
 * themselves substitution-registered (inside a parent wrap already) are
 * left to the registered entry. */
/* A call whose result is a view (a slice or a `ptr`) may return one into a
 * string argument, as `string.bytes(s)` does: a temporary passed to it lives
 * as a temporary does in C++, to the end of the statement that made it, so
 * the view is good for that statement. The statement's block releases it on
 * every exit, and a statement run again first releases the one before
 * (arg_drain_open). */
static int call_returns_view(ASTNode* call) {
    Type* t = call ? call->node_type : NULL;
    return t && (type_is_slice(t) || t->kind == TYPE_PTR);
}

/* R3: a callee borrows its arguments, so each must outlive the call. A
 * string read from a place the callee can reach and rewrite (a module `var`,
 * a field or an element, by any path) does not on its own: storing into that
 * place inside the call releases what the argument points at. The caller
 * holds such an argument for the call, a reference of its own released
 * after it. A local or a temporary of the caller needs no hold: the callee
 * cannot reach it. */
/* Is `e` a place a call can reach and store into: a field or an element, by
 * any path, or a module `var` no local shadows? */
static int reachable_place(CodeGenerator* gen, ASTNode* e) {
    if (!e) return 0;
    if (e->type == AST_MEMBER_ACCESS || e->type == AST_ARRAY_ACCESS) return 1;
    return e->type == AST_IDENTIFIER && e->value && !is_var_declared(gen, e->value) &&
           is_module_global_var(gen, e->value);
}

/* #3522: is `e` a read of a module-level string `var` (no local, parameter
 * or actor state of its name in scope)? Not in a file-scope initializer,
 * where nothing runs yet. */
int module_string_var_read(CodeGenerator* gen, const ASTNode* e) {
    /* By the var's declaration (is_module_string_var), not by how the read
     * was typed: a `ptr` var holding a string reads as a string where one
     * is wanted, and is the pointer it is (R4), with no lock; a contract's
     * read is left untyped. */
    return e && e->type == AST_IDENTIFIER && e->value && !gen->in_const_init &&
           !is_actor_state_var(gen, e->value) && !is_var_declared(gen, e->value) &&
           is_module_string_var(gen, e->value);
}

/* #3522: a read of the module-level string `var` `name`. Any thread may
 * store into the var while the value read is in use, and a store releases
 * the value it replaces, so the read takes a reference of its own, under
 * the var's lock (aether_string_var_take), into a temporary of the
 * statement: what the statement does with the value (compares it, prints
 * it, passes it to a call, takes it into a place) is done with a value no
 * store can free. The statement's block releases the temporary on every
 * exit, and a statement run again releases the one before, as for any
 * string read held for its statement (order_hoist_operand). Where no
 * statement is being emitted the var is read in place. */
static void emit_module_string_read(CodeGenerator* gen, const char* name) {
    if (!hoist_ready(gen)) {
        fprintf(gen->output, "%s", name);
        return;
    }
    const char* t = cg_internf("_ae_eo%d", g_order_counter++);
    hoist_declare_null(gen, "const char*", t);
    fprintf(gen->output, "(aether_unwind_track_str_place((const void*)&%s, NULL), "
            "aether_heap_str_free(%s), %s = aether_string_var_take(&%s, &%s))",
            t, t, t, name, module_string_var_lock(name));
    push_scoped_temp_free(gen, t);
}

/* #3568: does `e` read a module-level slice `var` (is_module_slice_var)? */
int module_slice_var_read(CodeGenerator* gen, const ASTNode* e) {
    return e && e->type == AST_IDENTIFIER && e->value && !gen->in_const_init &&
           !is_actor_state_var(gen, e->value) && !is_var_declared(gen, e->value) &&
           is_module_slice_var(gen, e->value);
}

/* #3787: a slice temporary `t` of a statement (a module `var`'s read, a
 * call's result read in place) given its value, with its journal token
 * `t_j` (declared beside it): the entry of the value before is forgotten
 * and that value released, then the new one is journaled when it holds a
 * reference, by its own mark. Decided afresh each time the statement runs,
 * so the token is what is in the journal: a value that holds none, the
 * view of memory no count covers a function returns, costs no journal
 * call. open, the value's C, then close. */
static void emit_slice_temp_set_open(CodeGenerator* gen, const char* t) {
    fprintf(gen->output, "aether_unwind_forget_tok(%s_j, (const void*)&%s), aether_slice_release(&%s), "
            "%s = (", t, t, t, t);
}

static void emit_slice_temp_set_close(CodeGenerator* gen, const char* t) {
    fprintf(gen->output, "), %s_j = aether_slice_journal((const void*)&%s, %s, aether_slice_release_at), %s",
            t, t, t, t);
}

/* The statement `t = v` for a slice temporary, `v` handing over the reference
 * `t` then holds: what it held is given back first. */
void emit_slice_temp_store(CodeGenerator* gen, const char* t, ASTNode* v) {
    fprintf(gen->output, "(void)(");
    emit_slice_temp_set_open(gen, t);
    generate_expression(gen, v);
    emit_slice_temp_set_close(gen, t);
    fprintf(gen->output, ");\n");
}

/* #3568: a read of the module-level slice `var` `name`, as a string var's
 * is (emit_module_string_read): any thread may store into the var while the
 * value read is in use, and a store releases the buffer it replaces, so the
 * read takes a reference of its own under the var's lock
 * (aether_slice_var_take), into a temporary of the statement its block gives
 * back on every exit. The 24 bytes of the slice are read whole under the
 * lock, never torn by a store. Where no statement is being emitted the var
 * is read in place. */
static void emit_module_slice_read(CodeGenerator* gen, const char* name) {
    if (!hoist_ready(gen)) {
        fprintf(gen->output, "%s", name);
        return;
    }
    const char* t = cg_internf("_ae_eo%d", g_order_counter++);
    hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", t, t));
    fprintf(gen->output, "(");
    emit_slice_temp_set_open(gen, t);
    fprintf(gen->output, "aether_slice_var_take(&%s, &%s)", name, module_string_var_lock(name));
    emit_slice_temp_set_close(gen, t);
    fprintf(gen->output, ")");
    push_scoped_slice_free(gen, t);
}

/* Is `e` a string read from such a place: the place itself, or `o ?? d` /
 * `o!` over a `string?` one? */
int string_reads_place(CodeGenerator* gen, ASTNode* e) {
    if (!e || !e->node_type || e->node_type->kind != TYPE_STRING) return 0;
    if ((e->type == AST_NULL_COALESCE || e->type == AST_TUPLE_UNWRAP) && e->child_count > 0)
        return reachable_place(gen, e->children[0]);
    return reachable_place(gen, e);
}

static int string_arg_held(CodeGenerator* gen, ASTNode* arg) {
    /* #3522: a module string `var` read holds its value for its statement
     * already, where a statement is being emitted (emit_module_string_read). */
    if (module_string_var_read(gen, arg) && hoist_ready(gen)) return 0;
    return string_reads_place(gen, arg);
}

/* Is `e` read with no effect and no temporary: a name, a literal, a field or
 * an element of one, or arithmetic over them? */
static int reads_plainly(CodeGenerator* gen, ASTNode* e) {
    if (!e) return 1;
    switch (e->type) {
        case AST_IDENTIFIER:
            return !module_string_var_read(gen, e) && !module_slice_var_read(gen, e);
        case AST_LITERAL: case AST_ARRAY_ACCESS: case AST_MEMBER_ACCESS:
            break;
        case AST_BINARY_EXPRESSION:
            if (!e->value || strcmp(e->value, "=") == 0) return 0;
            break;
        default:
            return 0;
    }
    for (int i = 0; i < e->child_count; i++)
        if (!reads_plainly(gen, e->children[i])) return 0;
    return 1;
}

/* #4188: `string.length(words[i])`: may a string read from a place be lent to
 * the call with no reference? The callee only reads it and runs nothing of the
 * program's (c_only_reads_strings), and no other argument does either, so
 * nothing stores into the place before the call is done with it. */
static int lent_in_place(CodeGenerator* gen, ASTNode* call, const char* func_name, int first_arg) {
    if (!func_name || !c_only_reads_strings(call_c_name(gen, func_name))) return 0;
    if (find_function_definition_by_name(gen->program, codegen_normalise_callee(func_name))) return 0;
    for (int i = first_arg; i < call->child_count; i++)
        if (!reads_plainly(gen, call->children[i])) return 0;
    return 1;
}

/* Room for one more hoisted argument: the slots double onto the heap once
 * the wrap's own are full. */
static void arg_drain_room(ArgDrainWrap* w) {
    if (w->count < w->cap) return;
    int cap = w->cap * 2;
    int inl = w->idx == w->idx_in;
    int** ints[] = { &w->idx, &w->closure, &w->scoped, &w->held, &w->taken };
    for (size_t k = 0; k < sizeof(ints) / sizeof(ints[0]); k++) {
        int* grown = (int*)aether_xrealloc(inl ? NULL : *ints[k], sizeof(int) * (size_t)cap);
        if (inl) memcpy(grown, *ints[k], sizeof(int) * (size_t)w->count);
        memset(grown + w->count, 0, sizeof(int) * (size_t)(cap - w->count));
        *ints[k] = grown;
    }
    const char** drop = (const char**)aether_xrealloc(inl ? NULL : (void*)w->drop,
                                                      sizeof(char*) * (size_t)cap);
    if (inl) memcpy(drop, w->drop, sizeof(char*) * (size_t)w->count);
    memset(drop + w->count, 0, sizeof(char*) * (size_t)(cap - w->count));
    w->drop = drop;
    w->cap = cap;
}

/* The slots arg_drain_room moved to the heap, given back. */
static void arg_drain_slots_free(ArgDrainWrap* w) {
    if (!w->idx || w->idx == w->idx_in) return;
    free(w->idx);
    free(w->closure);
    free(w->scoped);
    free(w->held);
    free(w->taken);
    free((void*)w->drop);
    w->idx = NULL;
}

static void arg_drain_select(CodeGenerator* gen, ASTNode* expr, int first_arg,
                             const char* func_name, ASTNode* closure, int is_void,
                             ArgDrainWrap* w, ArgSelMode mode) {
    w->saved_count = g_arg_drain_count;
    w->count = 0;
    w->cap = ARG_DRAIN_INLINE;
    w->idx = w->idx_in;
    w->closure = w->closure_in;
    w->drop = w->drop_in;
    w->scoped = w->scoped_in;
    w->held = w->held_in;
    w->taken = w->taken_in;
    memset(w->closure_in, 0, sizeof(w->closure_in));
    memset(w->scoped_in, 0, sizeof(w->scoped_in));
    memset(w->held_in, 0, sizeof(w->held_in));
    memset(w->taken_in, 0, sizeof(w->taken_in));
    memset(w->drop_in, 0, sizeof(w->drop_in));
    if (!w->have_value && !is_void) return;
    int store_idx = mode == ARG_SEL_CALL && func_name ? container_store_value_index(gen, expr) : -1;
    for (int ai = first_arg; ai < expr->child_count; ai++) {
        arg_drain_room(w);
        ASTNode* arg = expr->children[ai];
        if (!arg) continue;
        int borrowed = call_arg_borrowed(gen, expr, func_name, ai, mode, store_idx);
        /* Arg-temp wrapping fires on heap-classified subexpressions:
         * function calls, AST_STRING_INTERP (`_aether_interp(...)`
         * allocates a heap buffer the caller is expected to own; inline as
         * an argument it leaked ~34 bytes per call on the
         * `outer(string_returning_call("seed-${i}"))` shape), and
         * AST_OR_ELSE (`f(g() or { ... })` yields a uniformly-heap string,
         * since the `or` lowering boxes both paths, with no consumer). */
        /* #2755: a closure cell's value lent to the call is held for it:
         * the call may rebind the cell (the closure it runs replacing
         * itself), and the store gives back the cell's reference. */
        if (mode == ARG_SEL_CALL && is_closure_cell_read(gen, arg)) {
            if (!arg_drain_lookup(arg)) {
                w->closure[w->count] = 2;
                w->idx[w->count++] = ai;
            }
            continue;
        }
        /* A callee that frees or keeps its argument takes the place's own
         * reference, so a hold of it would be what it takes instead. */
        if (mode == ARG_SEL_CALL && string_arg_held(gen, arg) && borrowed) {
            if (lent_in_place(gen, expr, func_name, first_arg)) continue;
            if (!arg_drain_lookup(arg)) {
                w->closure[w->count] = 0;
                w->held[w->count] = 1;
                w->scoped[w->count] = call_returns_view(expr) && hoist_ready(gen);
                w->idx[w->count++] = ai;
            }
            continue;
        }
        /* #3006 (R3): an `if` giving a fresh string or closure in one of
         * its branches is a fresh argument, as a call's result is: its temp
         * takes each branch (a fresh value moved in, any other retained)
         * and is released after the call. One wrapped into an optional or a
         * tuple parameter is that argument's temporary's
         * (emit_composite_arg_temp). */
        if (arg->type == AST_IF_EXPRESSION && arg->node_type && !type_is_slice(arg->node_type) &&
            branch_value_has_fresh(gen, arg)) {
            Type* at = arg->node_type;
            TypeKind pk = func_name ? lookup_callee_param_kind(gen, func_name, ai) : TYPE_UNKNOWN;
            if (arg_drain_lookup(arg) || pk == TYPE_OPTIONAL || pk == TYPE_TUPLE) continue;
            if (at->kind == TYPE_STRING && borrowed) {
                w->closure[w->count] = 0;
                w->scoped[w->count] = call_returns_view(expr) && hoist_ready(gen);
            } else if (mode != ARG_SEL_OPERATOR && borrowed && at->kind == TYPE_FUNCTION &&
                       !at->is_fnptr && owned_closure_arg_drainable(gen, expr, func_name, ai)) {
                w->closure[w->count] = 1;
            } else {
                continue;
            }
            w->taken[w->count] = 1;
            w->idx[w->count++] = ai;
            continue;
        }
        /* #3549: a slice that owns the buffer it holds, made for the call:
         * slice ownership marks the arguments it gives the call to release (a
         * fresh buffer given to a parameter that does not keep it, #3568: a
         * callee that keeps it takes its own reference), and the call releases
         * it as the local it would have been bound to would be. */
        if ((arg->type == AST_FUNCTION_CALL || arg->type == AST_IF_EXPRESSION ||
             arg->type == AST_MATCH_STATEMENT || arg->type == AST_SLICE_EXPR ||
             arg->type == AST_TUPLE_UNWRAP || arg->type == AST_SEND_ASK ||
             arg->type == AST_OR_ELSE || arg->type == AST_NULL_COALESCE) &&
            type_is_slice(arg->node_type) &&
            annotation_has_marker(arg->annotation, "slice_temp")) {
            if (mode != ARG_SEL_OPERATOR && borrowed && !arg_drain_lookup(arg) &&
                !order_held(arg)) {
                w->closure[w->count] = 3;
                w->drop[w->count] = "aether_slice_release_at";
                w->idx[w->count++] = ai;
            }
            continue;
        }
        /* An operand of any other type is read by the comparison's own
         * code: a closure against `null`, an optional, a number. */
        if (mode == ARG_SEL_OPERATOR && !(arg->node_type && arg->node_type->kind == TYPE_STRING))
            continue;
        /* #2518: a capturing closure literal, as #2507 does a handed-over
         * closure: its only reference is the argument (a list that stores
         * it takes its own). */
        int literal_arg = arg->type == AST_CLOSURE &&
                          !(arg->value && strcmp(arg->value, "trailing") == 0);
        /* A call (it may hand over a closure too), or a fresh string
         * temporary of any kind is_fresh_heap_string_temp names, the one
         * list (#3165: an ask's reply, passed straight on, leaked). */
        int fresh_closure = arg->node_type && arg->node_type->kind == TYPE_FUNCTION &&
                            !arg->node_type->is_fnptr && arg->type != AST_CLOSURE &&
                            closure_value_is_fresh(gen, arg);
        if (arg->type != AST_FUNCTION_CALL && !literal_arg && !fresh_closure &&
            !is_fresh_heap_string_temp(gen, arg)) continue;
        if (arg_drain_lookup(arg)) continue;
        /* #2507: a closure a call hands over, or an ask, an `or`, a `!` or
         * a `??` over one (closure_value_is_fresh), passed on as an argument
         * anywhere in an expression: dead after the call when the parameter
         * keeps nothing. */
        if (literal_arg || fresh_closure) {
            if (mode != ARG_SEL_OPERATOR && borrowed &&
                owned_closure_arg_drainable(gen, expr, func_name, ai)) {
                w->closure[w->count] = 1;
                w->idx[w->count++] = ai;
            }
            continue;
        }
        if (!is_heap_string_expr(gen, arg) || !borrowed) continue;
        /* Wrapped into an optional or a tuple parameter, the string is that
         * argument's temporary's (emit_composite_arg_temp). */
        TypeKind pk = func_name ? lookup_callee_param_kind(gen, func_name, ai) : TYPE_UNKNOWN;
        if (pk == TYPE_OPTIONAL || pk == TYPE_TUPLE) continue;
        w->scoped[w->count] = call_returns_view(expr) && hoist_ready(gen);
        w->closure[w->count] = 0;
        w->idx[w->count++] = ai;
    }
}

/* Open the wrap: declare and fill each temp, bind the arguments to them
 * (generate_expression then emits the temp's name for each), and start the
 * `_ae_ad_r` result. The callee's own emission follows. */
/* A callee that is a name or a field path read through names (`f`, `h.cb`,
 * `a.b.cb`): reading it again has no effect and gives the same closure, so
 * a closure call may name it twice (`.fn`, `.env`). Anything else, an
 * index or a call among them, is evaluated once into a temp (#3099). */
static int closure_callee_is_path(ASTNode* e) {
    while (e && e->type == AST_MEMBER_ACCESS && e->child_count > 0) e = e->children[0];
    return e && e->type == AST_IDENTIFIER;
}

static void arg_drain_open(CodeGenerator* gen, ASTNode* expr, ArgDrainWrap* w) {
    if (w->count == 0) return;
    char** names = (char**)aether_xrealloc(NULL, sizeof(char*) * (size_t)w->count);
    seq_open(gen, &w->seq);
    /* Pre-mint all temp names BEFORE recursing into generate_expression:
     * the recursion may itself open inner wraps and mint their own temps,
     * advancing g_arg_drain_counter. Reserving names up front keeps the
     * outer and inner names distinct. */
    for (int h = 0; h < w->count; h++) {
        names[h] = arg_drain_mint_name();
    }
    /* Emit each temp's decl. The arg's generate_expression may register
     * inner substitutions on the registry stack; those are bound to
     * inner-arg nodes and won't collide with our outer names because the
     * counter advanced. */
    for (int h = 0; h < w->count; h++) {
        ASTNode* arg = expr->children[w->idx[h]];
        /* Non-const: the temp stands in for the argument at whatever
         * parameter it feeds, and a callee taking `void*` (or `char*`) got
         * -Wincompatible-pointer-types-discards-qualifiers from a `const
         * char*` temp. The value is a fresh heap string this wrap owns and
         * frees, so there is nothing const about it. */
        if (w->closure[h] == 3) {
            seq_let_named(gen, &w->seq, "AetherSlice", names[h]);
            generate_expression(gen, arg);
        } else if (w->closure[h]) {
            seq_let_named(gen, &w->seq, "_AeClosure", names[h]);
            if (w->taken[h]) {
                emit_closure_take(gen, arg);
            } else {
                if (w->closure[h] == 2) fprintf(gen->output, "_aether_closure_retain(");
                generate_expression(gen, arg);
                if (w->closure[h] == 2) fprintf(gen->output, ")");
            }
        } else if (w->scoped[h]) {
            /* Journaled where it is set, at the frame of the block that
             * releases it: the declaration is hoisted ahead of the whole
             * statement, which may be a `try` around this block. */
            hoist_declare_null(gen, "char*", names[h]);
            fprintf(gen->output, "aether_unwind_track_str_place((const void*)&%s, NULL), "
                    "aether_heap_str_free(%s), %s = (char*)(", names[h], names[h], names[h]);
            if (w->held[h]) fprintf(gen->output, "aether_uniform_heap_str((const char*)(");
            if (w->taken[h]) emit_string_take(gen, arg, NULL);
            else generate_expression(gen, arg);
            if (w->held[h]) fprintf(gen->output, "), 0)");
            fprintf(gen->output, ")");
            push_scoped_temp_free(gen, names[h]);
        } else {
            seq_let_named(gen, &w->seq, "char*", names[h]);
            fprintf(gen->output, w->held[h] ? "(char*)aether_uniform_heap_str((const char*)(" : "(char*)(");
            if (w->taken[h]) emit_string_take(gen, arg, NULL);
            else generate_expression(gen, arg);
            fprintf(gen->output, w->held[h] ? "), 0)" : ")");
        }
        seq_next(gen, &w->seq);
        /* #2923: journaled for the call, which may panic, with a token the
         * forget after the call reads (`<temp>_j`): #3787 for a slice, only
         * when it holds a reference, by its own mark; #3840 for a held
         * string and a closure, whose track says whether it wrote an entry
         * (outside every frame it writes none, and the forget is skipped).
         * A panic still drains every place that was journaled. */
        if (w->scoped[h]) continue;
        seq_let_named(gen, &w->seq, "int", cg_internf("%s_j", names[h]));
        if (w->closure[h] == 3)
            fprintf(gen->output, "aether_slice_journal((const void*)&%s, %s, %s)", names[h], names[h],
                    w->drop[h]);
        else if (w->closure[h])
            fprintf(gen->output, "aether_unwind_track((const void*)&%s, _aether_closure_drop_unwind)",
                    names[h]);
        else
            fprintf(gen->output, "aether_unwind_track_str_place((const void*)&%s, NULL)", names[h]);
        seq_next(gen, &w->seq);
    }
    /* Now bind the outer-arg to outer-temp substitutions. The bind
     * transfers ownership of the name string; arg_drain_truncate frees
     * it. */
    for (int h = 0; h < w->count; h++) {
        arg_drain_bind(expr->children[w->idx[h]], names[h]);
    }
    free(names);
    /* A void parent emits the call bare (no _ae_ad_r); the wrap yields void
     * through the final free in arg_drain_close. */
    w->r = NULL;
    if (w->have_value) {
        w->r = seq_let(gen, &w->seq, w->ret_ct ? w->ret_ct : get_c_type(w->ret_type), "_ae_ad_r");
    }
}

/* Close the wrap, if one was opened: the per-temp free, the wrap's value,
 * and its end. */
static void arg_drain_close(CodeGenerator* gen, ASTNode* expr, ArgDrainWrap* w) {
    if (w->count == 0) return;
    for (int h = 0; h < w->count; h++) {
        /* Look up the temp name we registered. Names are stable across
         * the wrap's scope. */
        const char* nm = arg_drain_lookup(expr->children[w->idx[h]]);
        if (!nm || w->scoped[h]) continue;
        seq_next(gen, &w->seq);
        fprintf(gen->output, "aether_unwind_forget_tok(%s_j, (const void*)&%s)", nm, nm);
        seq_next(gen, &w->seq);
        if (w->closure[h] == 3) {
            fprintf(gen->output, "%s((const void*)&%s)", w->drop[h], nm);
        } else if (w->closure[h]) {
            fprintf(gen->output, "_aether_closure_env_release(%s.env)", nm);
        } else {
            fprintf(gen->output, "aether_heap_str_free(%s)", nm);
        }
    }
    if (w->have_value) {
        /* In statement position the value is discarded, and a bare
         * `_ae_ad_r;` there is -Wunused-value in the user's own build
         * (`fs.delete("${dir}/f")` warned). Cast it away: the wrap then
         * yields void, which is all a statement wants. */
        seq_next(gen, &w->seq);
        fprintf(gen->output, w->discarded ? "(void)%s" : "%s", w->r);
    }
    /* A void parent: the trailing free is the last part, so the wrap
     * yields void. */
    seq_close(gen, &w->seq);
    arg_drain_truncate(w->saved_count);
    arg_drain_slots_free(w);
}

/* #3549: `node` lowered by `emit` as the builtin `name` with no value (a
 * statement's `print`), its arguments borrowed as every builtin's are: a
 * fresh one is held in a temporary and released once the lowering has
 * read it (arg_drain_select). */
void emit_with_builtin_args(CodeGenerator* gen, ASTNode* node, const char* name,
                            void (*emit)(CodeGenerator* gen, ASTNode* node)) {
    ArgDrainWrap w;
    memset(&w, 0, sizeof(w));
    w.discarded = 1;
    arg_drain_select(gen, node, 0, name, NULL, 1, &w, ARG_SEL_BUILTIN);
    arg_drain_open(gen, node, &w);
    emit(gen, node);
    arg_drain_close(gen, node, &w);
}

/* Returns 1 if the expression has any side effects (function calls, sends).
 * Shared by the series-collapse optimizer in codegen_stmt.c and the
 * interpolation-segment hoist below. */
int codegen_expr_has_side_effects(ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_FUNCTION_CALL ||
        node->type == AST_SEND_FIRE_FORGET ||
        node->type == AST_SEND_ASK ||
        // va_arg advances the va_list each evaluation; va_start/va_end
        // mutate it too. Treating them as impure stops the series-
        // collapse optimizer from hoisting/folding them (which would
        // read the wrong number of varargs). Issue #536.
        node->type == AST_VA_ARG ||
        node->type == AST_VA_START ||
        node->type == AST_VA_END) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (codegen_expr_has_side_effects(node->children[i])) return 1;
    }
    return 0;
}

/* --- String-interpolation segment helpers (#2195) --------------------
 *
 * An AST_STRING_INTERP's children alternate between text pieces (string
 * literals, spliced into the format string) and `${expr}` segments (the
 * printf varargs). */

/* A text piece of the interpolation, as opposed to a `${expr}` segment. */
int interp_segment_is_text(ASTNode* ch) {
    return ch && ch->type == AST_LITERAL && ch->node_type &&
           ch->node_type->kind == TYPE_STRING;
}

/* A `${expr}` segment that is a CALL producing an owned heap string, or a
 * nested interpolation (always heap), which the enclosing interpolation
 * must free once printf / _aether_interp has read it. */
int interp_segment_is_heap_call(CodeGenerator* gen, ASTNode* ch) {
    if (!ch) return 0;
    /* An `or` over a heap value slot yields a string of its own (the
     * handler's default boxed): read by the interpolation, it leaked. Its
     * node's own type is not reliably stamped; is_heap_string_expr reads the
     * fallible's value slot. */
    if (ch->type == AST_OR_ELSE) return is_heap_string_expr(gen, ch);
    TypeKind tk = ch->node_type ? ch->node_type->kind : TYPE_UNKNOWN;
    if (tk != TYPE_STRING && tk != TYPE_PTR) return 0;
    /* The kinds that make a fresh string are is_fresh_heap_string_temp's
     * one list: a call, an interpolation, an unwrap (#2750), an ask's
     * reply (#3165, which a segment read without freeing). */
    return is_fresh_heap_string_temp(gen, ch);
}

/* --- Variables bound to a closure literal (#2513) -----------------------
 *
 * closure_var_map records which closure literal a variable holds, so
 * `call(f)` can call that closure's C function directly. A variable is
 * named by the scope that declares it as well as by its name. Keyed by the
 * name alone, `f()` on an `fn` parameter of one function dispatched to the
 * closure bound to a local `f` of an unrelated function, with the
 * parameter's env. A scope is named as discover_closures_scoped names it:
 * a function's name, "main", or a receive arm's or a hoisted closure's
 * synthetic name. In a closure's scope, a name the closure captures is the
 * enclosing scope's variable; any other name (a parameter, a local) is the
 * closure's own. */

static void closure_scope_name(ASTNode* closure, char* buf, size_t n);

/* The gen->closures entry of the hoisted closure whose scope is `scope`. */
static int closure_info_for_scope(CodeGenerator* gen, const char* scope) {
    if (!scope || strncmp(scope, "__closure_", 10) != 0) return -1;
    for (int k = 0; k < gen->closure_count; k++) {
        char nm[64];
        closure_scope_name(gen->closures[k].closure_node, nm, sizeof(nm));
        if (strcmp(nm, scope) == 0) return k;
    }
    return -1;
}

/* The scope whose variable `name` is, seen from `scope`. */
static const char* closure_var_owner(CodeGenerator* gen, const char* scope,
                                     const char* name) {
    for (int depth = 0; depth < 256; depth++) {
        int k = closure_info_for_scope(gen, scope);
        if (k < 0) return scope;
        int captured = 0;
        for (int j = 0; j < gen->closures[k].capture_count && !captured; j++)
            captured = strcmp(gen->closures[k].captures[j], name) == 0;
        if (!captured) return scope;
        scope = gen->closures[k].parent_func;
    }
    return scope;
}

static int closure_var_index(CodeGenerator* gen, const char* scope, const char* name) {
    if (!name) return -1;
    const char* owner = closure_var_owner(gen, scope, name);
    for (int i = 0; i < gen->closure_var_count; i++) {
        const struct ClosureVarMap* e = &gen->closure_var_map[i];
        if (!e->var_name || strcmp(e->var_name, name) != 0) continue;
        if (e->scope ? (owner && strcmp(e->scope, owner) == 0) : !owner) return i;
    }
    return -1;
}

/* The closure literal `name` holds in `scope`, or -1 when it holds none
 * this program can name (a parameter, a call's result, or a variable bound
 * to more than one literal). */
int closure_var_id(CodeGenerator* gen, const char* scope, const char* name) {
    int i = closure_var_index(gen, scope, name);
    return i >= 0 ? gen->closure_var_map[i].closure_id : -1;
}

/* Record that `name` in `scope` is bound to closure `cid`. A variable
 * bound to two different literals has no single one: -1. */
void closure_var_bind(CodeGenerator* gen, const char* scope, const char* name, int cid) {
    int i = closure_var_index(gen, scope, name);
    if (i >= 0) {
        if (gen->closure_var_map[i].closure_id != cid) gen->closure_var_map[i].closure_id = -1;
        return;
    }
    if (gen->closure_var_count >= gen->closure_var_capacity) {
        gen->closure_var_capacity = gen->closure_var_capacity ? gen->closure_var_capacity * 2 : 16;
        gen->closure_var_map = aether_xrealloc(gen->closure_var_map,
            gen->closure_var_capacity * sizeof(gen->closure_var_map[0]));
    }
    const char* owner = closure_var_owner(gen, scope, name);
    gen->closure_var_map[gen->closure_var_count].scope = owner ? strdup(owner) : NULL;
    gen->closure_var_map[gen->closure_var_count].var_name = strdup(name);
    gen->closure_var_map[gen->closure_var_count].closure_id = cid;
    gen->closure_var_count++;
}

/* --- Left-to-right operand order (#2478) ------------------------------
 *
 * C leaves unspecified the order in which a call's arguments, the two
 * operands of `+` or `<`, and the initialisers of a compound literal or an
 * array are evaluated, and two unsequenced writes of one object
 * (`f(i++, i++)`) are undefined behaviour. GCC evaluates call arguments
 * right to left on the Windows target, so `f(i++, i)` read the incremented
 * `i` first. Aether evaluates operands left to right: when an operand
 * conflicts with a later one (one writes a variable the other reads or
 * writes, or a call in one can change what the other reads), the earlier
 * one is evaluated first, into a temporary, in source order. Operands no
 * later one conflicts with stay inline, where they run after every
 * temporary, so a list without such a pair is emitted as it always was. */

static int is_assignment_op(const char* op);

/* The variable an assignment target or a `++` / `--` operand writes: the
 * name itself, or the root of a target reached through a field or an
 * index. */
static const char* order_lvalue_root(ASTNode* lhs) {
    while (lhs) {
        if (lhs->type == AST_IDENTIFIER) return lhs->value;
        if ((lhs->type == AST_MEMBER_ACCESS || lhs->type == AST_ARRAY_ACCESS) &&
            lhs->child_count > 0) {
            lhs = lhs->children[0];
            continue;
        }
        return NULL;
    }
    return NULL;
}

/* The variable `node` itself writes (`v++`, `--v`, `v = e`, `a[i] += e`),
 * or NULL. */
static const char* order_write_target(ASTNode* node) {
    if (node->type == AST_UNARY_EXPRESSION && node->value && node->child_count == 1 &&
        (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0))
        return order_lvalue_root(node->children[0]);
    if (((node->type == AST_BINARY_EXPRESSION && is_assignment_op(node->value)) ||
         node->type == AST_ASSIGNMENT) && node->child_count >= 1)
        return order_lvalue_root(node->children[0]);
    if (node->type == AST_COMPOUND_ASSIGNMENT || node->type == AST_VARIABLE_DECLARATION)
        return node->value;
    /* `va_arg(vap, T)` advances the list it reads. */
    if (node->type == AST_VA_ARG && node->child_count >= 1)
        return order_lvalue_root(node->children[0]);
    return NULL;
}

/* A closure literal's body runs when it is called, not where the literal
 * stands, so it writes nothing and calls nothing there. It does read the
 * variables it captures as it is made (a copy of each, unless a closure
 * writes it), so a mention inside it is a read at the literal (#2516):
 * `f(i++, || { return i })` makes the closure after the step. */

static int order_mentions(ASTNode* node, const char* name) {
    if (!node || !name) return 0;
    if (node->type == AST_IDENTIFIER && node->value && strcmp(node->value, name) == 0) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_mentions(node->children[i], name)) return 1;
    return 0;
}

/* Does `x` write a variable that `y` reads or writes? */
static int order_writes_what_other_uses(ASTNode* x, ASTNode* y) {
    if (!x || x->type == AST_CLOSURE) return 0;
    const char* t = order_write_target(x);
    if (t && order_mentions(y, t)) return 1;
    for (int i = 0; i < x->child_count; i++)
        if (order_writes_what_other_uses(x->children[i], y)) return 1;
    return 0;
}

static int order_has_call(ASTNode* node) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if (node->type == AST_FUNCTION_CALL || node->type == AST_SEND_FIRE_FORGET ||
        node->type == AST_SEND_ASK || node->type == AST_VA_ARG ||
        node->type == AST_VA_START || node->type == AST_VA_END) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_has_call(node->children[i])) return 1;
    return 0;
}

/* What a call can change. A call reaches no plain local of its caller: it
 * can write a module global, a variable it shares with a closure it runs
 * (a promoted capture), and memory it is handed by reference (a pointer, an
 * array, a slice). What a function of this program writes is read off its
 * body, through the functions it calls. A call whose body the compiler
 * cannot see is opaque: a C extern, a C function pointer, a closure, and a
 * function of the program that makes such a call. An opaque call may write
 * anything (a C global, a buffer reached through a stored pointer, the
 * state behind a handle it is given), so it is ordered against every later
 * operand that calls anything, reads a shared variable, or reads memory
 * through a pointer, a field or an index (#2524). Nothing in a declaration
 * narrows it: a mark on the parameters an extern writes through would still
 * leave its other effects unknown, and holding the earlier operand in a
 * temporary costs nothing once the C compiler has optimised. Operands that
 * read only plain locals and literals stay inline.
 *
 * Memory a call writes through a pointer or a slice may be what another
 * pointer of the caller reaches: one it keeps in a module variable, one it
 * was handed under another name, one read out of a field (#2813). So a
 * call that writes through any pointer or slice is ordered against every
 * operand that reads through one (a field of a pointer, an element of a
 * slice, a pointer or slice handed to a call, a call that reads through
 * one, a call the compiler cannot see), not only against reads rooted at
 * the argument it writes through. A call that reads through a pointer it
 * was not handed (one kept in a module variable, one inside a struct value
 * it was handed) reads memory a call that writes through a pointer may
 * change, in either order (#2813).
 *
 * The effects are a property of the call graph: a function's are its
 * body's and its callees'. They are solved over the functions a query
 * reaches, component by component (order_fn_effects), so mutually
 * recursive functions get the same answer whichever is asked about first,
 * in time linear in the size of the call graph. */

typedef struct OrderFnEffects {
    ASTNode* fn;
    int opaque;                /* makes a call the compiler cannot see */
    int writes_shared;         /* a module global, or runs a closure */
    unsigned writes_through;   /* bit k: memory its parameter k reaches */
    int writes_memory;         /* writes through any pointer or slice */
    int reads_memory;          /* reads through any pointer or slice */
    int solved;                /* the fields above are final */
    int* callees;              /* the entries its body calls (once each) */
    int ncallees;
    int scc_index;             /* Tarjan: order of discovery, -1 unseen */
    int scc_low;
    int scc_on_stack;
} OrderFnEffects;

/* The definition a call runs, when it is a function of this program, or
 * the declaration of the extern it is. For a clause set it is the first
 * clause, whose entry stands for the whole set (order_fn_clause). */
static ASTNode* order_callee_def(CodeGenerator* gen, ASTNode* call) {
    if (!call->value || !gen->program) return NULL;
    const char* fn = codegen_normalise_callee(call->value);
    if (!fn) return NULL;
    ASTNode* def = find_function_definition_by_name(gen->program, fn);
    if (def) return def;
    ProgramIndex* ix = program_index(gen->program);
    return ix ? (ASTNode*)strmap_get(&ix->externs, fn) : NULL;
}

static int order_is_closure_type(Type* t) {
    return t && t->kind == TYPE_FUNCTION && !t->is_fnptr;
}

/* Does `call` run a closure: `call(f, ...)`, or a callee handed a closure
 * it may run? A closure called by its name (`f(x)`) is `call(f, x)` here:
 * the typechecker rewrites every call of a closure-typed name to it. */
static int order_call_runs_closure(ASTNode* call) {
    for (int i = 0; i < call->child_count; i++) {
        ASTNode* a = call->children[i];
        if (a && (a->type == AST_CLOSURE || order_is_closure_type(a->node_type))) return 1;
    }
    return !call->value || strcmp(call->value, "call") == 0;
}

/* The variable an argument hands a call by reference (a pointer, an array
 * or a slice, or a field or element reached from one, or the address of
 * one, `&w` or `&w.items`), or NULL. An address was no reference here
 * (#4055): `move(&w)` wrote `w.data` through its parameter, and nothing
 * ordered it against a read of `w.data` beside it. */
static const char* order_ref_arg_root(ASTNode* arg) {
    while (arg && (arg->type == AST_SLICE_FROM_ARRAY || arg->type == AST_SLICE_TO_PTR ||
                   arg->type == AST_NAMED_ARG) &&
           arg->child_count > 0)
        arg = arg->children[0];
    if (!arg || !arg->node_type ||
        (arg->node_type->kind != TYPE_PTR && arg->node_type->kind != TYPE_ARRAY)) return NULL;
    if (arg->type == AST_UNARY_EXPRESSION && arg->value && strcmp(arg->value, "&") == 0 &&
        arg->child_count == 1)
        return order_lvalue_root(arg->children[0]);
    return order_lvalue_root(arg);
}

/* The lvalue `node` writes through (`p.x = v`, `a[i]++`), or NULL for a
 * bare variable, whose write a callee keeps to itself. */
static ASTNode* order_through_lvalue(ASTNode* node) {
    ASTNode* lv = NULL;
    if (node->type == AST_UNARY_EXPRESSION && node->value && node->child_count == 1 &&
        (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0))
        lv = node->children[0];
    else if (((node->type == AST_BINARY_EXPRESSION && is_assignment_op(node->value)) ||
              node->type == AST_ASSIGNMENT) && node->child_count >= 1)
        lv = node->children[0];
    return (lv && (lv->type == AST_MEMBER_ACCESS || lv->type == AST_ARRAY_ACCESS)) ? lv : NULL;
}

/* Is `t` a reference to memory the caller may share: a pointer, or a slice
 * (an unsized array, `{ ptr, len }`)? A fixed-size array is a value. */
static int order_is_memory_ref(const Type* t) {
    return t && (t->kind == TYPE_PTR || (t->kind == TYPE_ARRAY && t->array_size <= 0));
}

/* Does the lvalue or read `node` (a field or an element, at any depth)
 * reach its memory through a pointer or a slice? */
static int order_access_through_memory(const ASTNode* node) {
    while (node && (node->type == AST_MEMBER_ACCESS || node->type == AST_ARRAY_ACCESS) &&
           node->child_count > 0) {
        const ASTNode* obj = node->children[0];
        if (obj && order_is_memory_ref(obj->node_type)) return 1;
        node = obj;
    }
    return 0;
}

/* The position of `fn`'s parameter `name` among its parameters, which is
 * the position of the argument a call hands it: a literal or a list pattern
 * takes a position too (`wr(0, b: *Box)` has `b` second), and a guard or a
 * contract between them takes none. */
static int order_param_index(ASTNode* fn, const char* name) {
    for (int k = 0; name && k < 32; k++) {
        ASTNode* p = fn_param_at(fn, k);
        if (!p) return -1;
        if ((p->type == AST_PATTERN_VARIABLE || p->type == AST_VARIABLE_DECLARATION) &&
            p->value && strcmp(p->value, name) == 0) return k;
    }
    return -1;
}

/* order_param_index for a write through the parameter `name`, which reaches
 * its caller's memory: -1 for a fixed-size array parameter, the function's
 * own copy of the caller's array (#2516, as E0900 treats it, #2785). A store
 * into it, or into it by a callee handed it, changes nothing a caller reads,
 * and marked as one, the caller's later reads of the array it passed were
 * held in temporaries for nothing (#2887). */
static int order_shared_param_index(ASTNode* fn, const char* name) {
    int k = order_param_index(fn, name);
    ASTNode* p = k >= 0 ? fn_param_at(fn, k) : NULL;
    return p && type_is_sized_array(p->node_type) ? -1 : k;
}

/* What a call of entry `fn` runs (#2857). `fn` is the definition
 * order_callee_def finds for a name: the first clause of a clause set, and a
 * call of the set may run any clause, so its effects are every clause's.
 * Clause `k` of the set `fn` is, or `fn` itself for a single definition. */
static int order_fn_clause_count(CodeGenerator* gen, ASTNode* fn) {
    const DefClauses* dc = fn_def_clause_set(gen->program, fn);
    return dc ? dc->count : 1;
}

static ASTNode* order_fn_clause(CodeGenerator* gen, ASTNode* fn, int k) {
    const DefClauses* dc = fn_def_clause_set(gen->program, fn);
    return dc ? (k < dc->count ? dc->nodes[k] : NULL) : (k == 0 ? fn : NULL);
}

/* A child of a clause that a call of it evaluates: its body, its guard
 * (which the set's dispatcher tests), a `requires` or an `ensures` check
 * (unless --no-contracts drops them). Its parameter patterns only compare
 * and bind what the call was handed. */
static int order_clause_part_runs(CodeGenerator* gen, const ASTNode* c) {
    if (!c) return 0;
    if (c->type == AST_BLOCK || c->type == AST_GUARD_CLAUSE) return 1;
    return (c->type == AST_REQUIRES_CLAUSE || c->type == AST_ENSURES_CLAUSE) &&
           !gen->no_contracts;
}

static int order_fn_effects(CodeGenerator* gen, ASTNode* fn);

/* The effects of the call `call`: its callee's entry in gen->order_fn_effects,
 * or -1 for a call the compiler cannot see through (an extern, a C function
 * pointer, a closure, a callee it cannot find). */
static int order_call_effects(CodeGenerator* gen, ASTNode* call) {
    if (order_call_runs_closure(call)) return -1;
    ASTNode* def = order_callee_def(gen, call);
    if (!def || def->type == AST_EXTERN_FUNCTION) return -1;
    int idx = order_fn_effects(gen, def);
    return gen->order_fn_effects[idx].opaque ? -1 : idx;
}

/* The effects of `node`, a part of `fn`'s own body, and of the calls in it,
 * ORed into `e`. */
static void order_scan_body(CodeGenerator* gen, ASTNode* fn, ASTNode* node, OrderFnEffects* e) {
    if (!node || node->type == AST_CLOSURE) return;
    const char* t = order_write_target(node);
    if (t && is_module_global_var(gen, t)) e->writes_shared = 1;
    ASTNode* lv = order_through_lvalue(node);
    int k = lv ? order_shared_param_index(fn, order_lvalue_root(lv)) : -1;
    if (k >= 0) e->writes_through |= 1u << k;
    if (lv && order_access_through_memory(lv)) e->writes_memory = 1;
    if ((node->type == AST_MEMBER_ACCESS || node->type == AST_ARRAY_ACCESS) &&
        order_access_through_memory(node)) e->reads_memory = 1;
    if (node->type == AST_FUNCTION_CALL) {
        int idx = order_call_effects(gen, node);
        if (idx < 0) {
            e->opaque = 1;
        } else {
            if (gen->order_fn_effects[idx].writes_shared) e->writes_shared = 1;
            if (gen->order_fn_effects[idx].writes_memory) e->writes_memory = 1;
            if (gen->order_fn_effects[idx].reads_memory) e->reads_memory = 1;
            unsigned c_through = gen->order_fn_effects[idx].writes_through;
            for (int i = 0, a = 0; i < node->child_count && a < 32; i++) {
                ASTNode* arg = node->children[i];
                if (arg && arg->type == AST_CLOSURE && arg->value &&
                    strcmp(arg->value, "trailing") == 0) continue;
                if (c_through & (1u << a)) {
                    int pk = order_shared_param_index(fn, order_ref_arg_root(arg));
                    if (pk >= 0) e->writes_through |= 1u << pk;
                }
                a++;
            }
        }
    } else if (node->type == AST_SEND_FIRE_FORGET || node->type == AST_SEND_ASK ||
               node->type == AST_VA_ARG) {
        /* A handler runs code the body does not show; a varargs read
         * advances state the caller handed over. */
        e->opaque = 1;
    }
    for (int i = 0; i < node->child_count; i++)
        order_scan_body(gen, fn, node->children[i], e);
}

/* The entry of `fn`, a function of this program, by a hash of its
 * definition (gen->order_fn_index, open addressing, an index + 1 per slot):
 * found, or added unsolved. */
static size_t order_fn_hash(const ASTNode* fn, int cap) {
    uint64_t h = (uint64_t)(uintptr_t)fn >> 4;
    h *= 0x9E3779B97F4A7C15ull;
    return (size_t)(h ^ (h >> 31)) & (size_t)(cap - 1);
}

static int order_fn_entry(CodeGenerator* gen, ASTNode* fn) {
    int cap = gen->order_fn_index_cap;
    for (size_t j = cap ? order_fn_hash(fn, cap) : 0; cap && gen->order_fn_index[j];
         j = (j + 1) & (size_t)(cap - 1)) {
        int i = gen->order_fn_index[j] - 1;
        if (gen->order_fn_effects[i].fn == fn) return i;
    }
    if (gen->order_fn_effect_count >= gen->order_fn_effect_capacity) {
        int ncap = gen->order_fn_effect_capacity ? gen->order_fn_effect_capacity * 2 : 32;
        gen->order_fn_effects = aether_xrealloc(gen->order_fn_effects,
                                                (size_t)ncap * sizeof(OrderFnEffects));
        gen->order_fn_effect_capacity = ncap;
    }
    int idx = gen->order_fn_effect_count++;
    gen->order_fn_effects[idx] = (OrderFnEffects){ .fn = fn, .scc_index = -1 };
    if ((gen->order_fn_effect_count) * 2 > cap) {
        int ncap = cap ? cap * 2 : 64;
        while (gen->order_fn_effect_count * 2 > ncap) ncap *= 2;
        int* t = (int*)calloc((size_t)ncap, sizeof(int));
        if (!t) {
            fprintf(stderr, "Fatal: out of memory indexing functions\n");
            exit(1);
        }
        for (int i = 0; i < gen->order_fn_effect_count; i++) {
            size_t j = order_fn_hash(gen->order_fn_effects[i].fn, ncap);
            while (t[j]) j = (j + 1) & (size_t)(ncap - 1);
            t[j] = i + 1;
        }
        free(gen->order_fn_index);
        gen->order_fn_index = t;
        gen->order_fn_index_cap = ncap;
    } else {
        size_t j = order_fn_hash(fn, cap);
        while (gen->order_fn_index[j]) j = (j + 1) & (size_t)(cap - 1);
        gen->order_fn_index[j] = idx + 1;
    }
    return idx;
}

/* The entries the calls in `node` (a part of a body) reach: the functions of
 * the program order_call_effects would look up, the edges of the graph the
 * effects are solved over. */
static void order_collect_callees(CodeGenerator* gen, ASTNode* node, int idx) {
    if (!node || node->type == AST_CLOSURE) return;
    if (node->type == AST_FUNCTION_CALL && !order_call_runs_closure(node)) {
        ASTNode* def = order_callee_def(gen, node);
        if (def && def->type != AST_EXTERN_FUNCTION) {
            int c = order_fn_entry(gen, def);
            OrderFnEffects* e = &gen->order_fn_effects[idx];
            e->callees = (int*)aether_xrealloc(e->callees, sizeof(int) * (size_t)(e->ncallees + 1));
            e->callees[e->ncallees++] = c;
        }
    }
    for (int i = 0; i < node->child_count; i++)
        order_collect_callees(gen, node->children[i], idx);
}

/* The edges of entry `i`: the calls in every part of every clause a call
 * of it runs. */
static void order_fn_collect_callees(CodeGenerator* gen, int i) {
    ASTNode* fn = gen->order_fn_effects[i].fn;
    int n = order_fn_clause_count(gen, fn);
    for (int k = 0; k < n; k++) {
        ASTNode* cl = order_fn_clause(gen, fn, k);
        for (int c = 0; cl && c < cl->child_count; c++)
            if (order_clause_part_runs(gen, cl->children[c]))
                order_collect_callees(gen, cl->children[c], i);
    }
}

/* Read entry `i`'s clauses once more with what their callees are known to
 * do; 1 when that adds an effect. Each clause is read against its own
 * parameters: a set's clauses may name them differently. */
static int order_fn_rescan(CodeGenerator* gen, int i) {
    OrderFnEffects e = gen->order_fn_effects[i];
    int n = order_fn_clause_count(gen, e.fn);
    for (int k = 0; k < n; k++) {
        ASTNode* cl = order_fn_clause(gen, e.fn, k);
        for (int c = 0; cl && c < cl->child_count; c++)
            if (order_clause_part_runs(gen, cl->children[c]))
                order_scan_body(gen, cl, cl->children[c], &e);
    }
    OrderFnEffects* cur = &gen->order_fn_effects[i];
    if (e.opaque == cur->opaque && e.writes_shared == cur->writes_shared &&
        e.writes_through == cur->writes_through && e.writes_memory == cur->writes_memory &&
        e.reads_memory == cur->reads_memory) return 0;
    cur->opaque = e.opaque;
    cur->writes_shared = e.writes_shared;
    cur->writes_through = e.writes_through;
    cur->writes_memory = e.writes_memory;
    cur->reads_memory = e.reads_memory;
    return 1;
}

/* Set while order_fn_effects solves: a query from a body being read gets
 * the entry as it stands. */
static int g_order_solving = 0;

/* The effects of calling `fn`, a function of this program: an index into
 * gen->order_fn_effects. The first query that reaches a function solves it
 * and every unsolved function its body reaches, by strongly connected
 * component of the call graph (Tarjan's algorithm, iterative), callees'
 * components first: a component's bodies are read with what the
 * components it calls do, final by then, and, when it is a cycle, reread
 * until a pass adds nothing. Each body is read once, a cycle's a few times,
 * so the time is linear in the size of the graph; one fixed point over
 * every reached function took a pass per level of a call chain. Answered
 * from a partial read instead, a function reached again while its own body
 * was being read (mutual recursion) fixed its caller's effects early, and
 * the answer depended on which function was asked about first (#2813). */
static int order_fn_effects(CodeGenerator* gen, ASTNode* fn) {
    int root = order_fn_entry(gen, fn);
    if (gen->order_fn_effects[root].solved || g_order_solving) return root;
    g_order_solving = 1;
    int* stack = NULL;         /* Tarjan's stack of entries */
    int nstack = 0, capstack = 0;
    int* frames = NULL;        /* the DFS: an entry, then its next edge */
    int nframes = 0, capframes = 0;
    int counter = 0;
#define ORDER_PUSH(arr, n, cap, v) do { \
        if ((n) == (cap)) { (cap) = (cap) ? (cap) * 2 : 64; \
            (arr) = (int*)aether_xrealloc((arr), sizeof(int) * (size_t)(cap)); } \
        (arr)[(n)++] = (v); } while (0)
    /* Visit: number it, read its edges, put it on both stacks. */
#define ORDER_VISIT(v) do { \
        OrderFnEffects* ve = &gen->order_fn_effects[(v)]; \
        ve->scc_index = ve->scc_low = counter++; \
        ve->scc_on_stack = 1; \
        ORDER_PUSH(stack, nstack, capstack, (v)); \
        order_fn_collect_callees(gen, (v)); \
        ORDER_PUSH(frames, nframes, capframes, (v)); \
        ORDER_PUSH(frames, nframes, capframes, 0); } while (0)
    ORDER_VISIT(root);
    while (nframes > 0) {
        int v = frames[nframes - 2];
        int pos = frames[nframes - 1];
        if (pos < gen->order_fn_effects[v].ncallees) {
            frames[nframes - 1] = pos + 1;
            int w = gen->order_fn_effects[v].callees[pos];
            OrderFnEffects* we = &gen->order_fn_effects[w];
            if (we->solved) continue;
            if (we->scc_index < 0) {
                ORDER_VISIT(w);
            } else if (we->scc_on_stack && we->scc_index < gen->order_fn_effects[v].scc_low) {
                gen->order_fn_effects[v].scc_low = we->scc_index;
            }
            continue;
        }
        nframes -= 2;
        OrderFnEffects* ve = &gen->order_fn_effects[v];
        if (nframes > 0) {
            OrderFnEffects* pe = &gen->order_fn_effects[frames[nframes - 2]];
            if (ve->scc_low < pe->scc_low) pe->scc_low = ve->scc_low;
        }
        if (ve->scc_low != ve->scc_index) continue;
        /* `v` roots a component: the entries above it on the stack. */
        int base = nstack;
        while (base > 0 && stack[base - 1] != v) base--;
        base--;
        int cycle = nstack - base > 1;
        for (int k = 0; k < gen->order_fn_effects[v].ncallees && !cycle; k++)
            cycle = gen->order_fn_effects[v].callees[k] == v;
        int changed;
        do {
            changed = 0;
            for (int k = base; k < nstack; k++)
                if (order_fn_rescan(gen, stack[k])) changed = 1;
        } while (cycle && changed);
        for (int k = base; k < nstack; k++) {
            OrderFnEffects* me = &gen->order_fn_effects[stack[k]];
            me->solved = 1;
            me->scc_on_stack = 0;
            free(me->callees);
            me->callees = NULL;
            me->ncallees = 0;
        }
        nstack = base;
    }
#undef ORDER_VISIT
#undef ORDER_PUSH
    free(stack);
    free(frames);
    g_order_solving = 0;
    return root;
}

void order_fn_effects_release(CodeGenerator* gen) {
    for (int i = 0; i < gen->order_fn_effect_count; i++)
        free(gen->order_fn_effects[i].callees);
    free(gen->order_fn_effects);
    gen->order_fn_effects = NULL;
    gen->order_fn_effect_count = 0;
    gen->order_fn_effect_capacity = 0;
    free(gen->order_fn_index);
    gen->order_fn_index = NULL;
    gen->order_fn_index_cap = 0;
}

/* A module global or a variable shared with a closure. */
static int order_is_shared_var(CodeGenerator* gen, const char* name) {
    return name && (is_module_global_var(gen, name) || is_promoted_capture(gen, name));
}

static int order_reads_shared_var(CodeGenerator* gen, ASTNode* node) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if (node->type == AST_IDENTIFIER && order_is_shared_var(gen, node->value)) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_reads_shared_var(gen, node->children[i])) return 1;
    return 0;
}

static int order_writes_shared_var(CodeGenerator* gen, ASTNode* node) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if (order_is_shared_var(gen, order_write_target(node))) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_writes_shared_var(gen, node->children[i])) return 1;
    return 0;
}

/* Does `node` read memory reached from `root`: a field or an element of it,
 * or `root` handed to a call by reference (a callee may read through it)?
 * `root` NULL matches any such read. */
static int order_reads_through(ASTNode* node, const char* root) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if (node->type == AST_MEMBER_ACCESS || node->type == AST_ARRAY_ACCESS) {
        const char* r = order_lvalue_root(node);
        if (r && (!root || strcmp(r, root) == 0)) return 1;
    }
    if (node->type == AST_FUNCTION_CALL) {
        for (int i = 0; i < node->child_count; i++) {
            const char* r = order_ref_arg_root(node->children[i]);
            if (r && (!root || strcmp(r, root) == 0)) return 1;
        }
    }
    for (int i = 0; i < node->child_count; i++)
        if (order_reads_through(node->children[i], root)) return 1;
    return 0;
}

/* Does `node` read the variable `root` itself, whole: a struct, a number, an
 * optional passed or stored as it is? */
static int order_reads_whole(ASTNode* node, const char* root) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if (node->type == AST_IDENTIFIER && node->value && strcmp(node->value, root) == 0) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_reads_whole(node->children[i], root)) return 1;
    return 0;
}

/* Does `node` read memory through a pointer or a slice: a field or an
 * element reached through one, one handed to a call (a callee may read
 * through it), or a call that reads through one it reaches some other way
 * (a module variable, a field of a struct it was handed), or that the
 * compiler cannot see? */
static int order_reads_memory(CodeGenerator* gen, ASTNode* node) {
    if (!node || node->type == AST_CLOSURE) return 0;
    if ((node->type == AST_MEMBER_ACCESS || node->type == AST_ARRAY_ACCESS) &&
        order_access_through_memory(node)) return 1;
    if (node->type == AST_FUNCTION_CALL) {
        for (int i = 0; i < node->child_count; i++) {
            ASTNode* a = node->children[i];
            while (a && (a->type == AST_SLICE_FROM_ARRAY || a->type == AST_SLICE_TO_PTR ||
                         a->type == AST_NAMED_ARG) && a->child_count > 0)
                a = a->children[0];
            if (a && order_is_memory_ref(a->node_type)) return 1;
        }
        int idx = order_call_effects(gen, node);
        if (idx < 0 || gen->order_fn_effects[idx].reads_memory) return 1;
    }
    if (node->type == AST_SEND_ASK || node->type == AST_SEND_FIRE_FORGET) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (order_reads_memory(gen, node->children[i])) return 1;
    return 0;
}

/* Can a call in `x` change what `y` reads, or read what `y` writes? */
static int order_call_affects(CodeGenerator* gen, ASTNode* x, ASTNode* y) {
    if (!x || x->type == AST_CLOSURE) return 0;
    if (x->type == AST_FUNCTION_CALL || x->type == AST_SEND_ASK ||
        x->type == AST_SEND_FIRE_FORGET || x->type == AST_VA_ARG) {
        /* Any call may read a shared variable `y` writes. */
        if (order_writes_shared_var(gen, y)) return 1;
        /* A send runs a handler, a varargs read advances the list: opaque. */
        int idx = x->type == AST_FUNCTION_CALL ? order_call_effects(gen, x) : -1;
        int shared = idx < 0 || gen->order_fn_effects[idx].writes_shared;
        unsigned through = idx < 0 ? 0 : gen->order_fn_effects[idx].writes_through;
        /* A shared variable it writes, read by `y` or by a call in `y`. */
        if (shared && (order_reads_shared_var(gen, y) || order_has_call(y))) return 1;
        /* An opaque call may write any memory `y` reads through. */
        if (idx < 0 && order_reads_through(y, NULL)) return 1;
        /* One that writes through a pointer or a slice may write what `y`
         * reaches through another, read there or by a call (#2813). */
        if (idx >= 0 && gen->order_fn_effects[idx].writes_memory && order_reads_memory(gen, y))
            return 1;
        for (int i = 0, a = 0; i < x->child_count && a < 32; i++) {
            ASTNode* arg = x->children[i];
            if (arg && arg->type == AST_CLOSURE && arg->value &&
                strcmp(arg->value, "trailing") == 0) continue;
            if (idx < 0 || (through & (1u << a))) {
                const char* r = order_ref_arg_root(arg);
                if (r && idx >= 0 && order_reads_through(y, r)) return 1;
                /* Handed its address, the callee writes the variable (#4305):
                 * `f(row, set(&row))` took `row` after `set` on GCC. An
                 * opaque one may. */
                if (r && arg->type == AST_UNARY_EXPRESSION && order_reads_whole(y, r)) return 1;
            }
            a++;
        }
    }
    for (int i = 0; i < x->child_count; i++)
        if (order_call_affects(gen, x->children[i], y)) return 1;
    return 0;
}

/* Must `x` and `y` run in source order? `gen` NULL weighs the writes
 * operands make themselves only. */
static int order_conflict(CodeGenerator* gen, ASTNode* x, ASTNode* y) {
    if (order_writes_what_other_uses(x, y) || order_writes_what_other_uses(y, x)) return 1;
    if (!gen) return 0;
    return order_call_affects(gen, x, y) || order_call_affects(gen, y, x);
}

/* An operand that can be held in a temporary. A literal has no order to
 * keep, and a fixed-size array's value is where it lives, which no operand
 * changes. A closure literal is a value like any other: the temp holds the
 * same env (#2516). */
static int order_hoistable(ASTNode* op) {
    if (!op || op->type == AST_LITERAL || op->type == AST_NULL_LITERAL) return 0;
    return !(op->node_type && type_is_sized_array(op->node_type));
}

static const char* ctl_lookup(const ASTNode* node);

/* An operand already standing for a temp: evaluated, with nothing left to
 * order. A construct run ahead of its statement (ctl_lookup) is one too. */
static int order_bound(ASTNode* op) {
    return op && (order_lookup(op) || arg_drain_lookup(op) || ctl_lookup(op));
}

/* Mark in `hoist` the operands a later operand conflicts with; 1 if any. */
static int order_hoist_set(CodeGenerator* gen, ASTNode** ops, int n, int* hoist) {
    int any = 0;
    for (int x = 0; x < n; x++) {
        hoist[x] = 0;
        if (!order_hoistable(ops[x]) || order_bound(ops[x])) continue;
        for (int y = x + 1; y < n; y++) {
            if (ops[y] && !order_bound(ops[y]) && order_conflict(gen, ops[x], ops[y])) {
                hoist[x] = 1;
                any = 1;
                break;
            }
        }
    }
    return any;
}

#define ORDER_MAX_OPERANDS 32

/* Room for the operands order_operands or ctl_operands lists for `e`, and
 * whether each is hoisted (#3574): ORDER_MAX_OPERANDS of them in the
 * struct, the heap past them. With only those, a call of more arguments, a
 * struct or message of more fields or a list of more elements was left in
 * C's unspecified order, so `f(i++, ..., i)` read `i` in either order. */
typedef struct {
    ASTNode** ops;
    int* hoist;
    int cap;
    ASTNode* ops_in[ORDER_MAX_OPERANDS];
    int hoist_in[ORDER_MAX_OPERANDS];
} OrderOps;

/* An upper bound of the operands either list holds for `e`: its children,
 * a send's message fields, an assignment target's indexes, and two. */
static int order_operand_room(const ASTNode* e) {
    if (!e) return 2;
    int n = 2 + e->child_count;
    for (int i = 0; i < e->child_count; i++) {
        /* A tuple literal gives its parts (order_add_operand), as an
         * argument, a named one or a field's value. */
        const ASTNode* c = e->children[i];
        if (c && (c->type == AST_NAMED_ARG || c->type == AST_ASSIGNMENT || c->type == AST_FIELD_INIT) &&
            c->child_count > 0)
            c = c->children[0];
        if (c && c->type == AST_TUPLE_LITERAL) n += order_operand_room(c);
    }
    if ((e->type == AST_SEND_FIRE_FORGET || e->type == AST_SEND_ASK) && e->child_count > 1 &&
        e->children[1])
        n += order_operand_room(e->children[1]);
    if (e->type == AST_BINARY_EXPRESSION && e->child_count > 0)
        for (const ASTNode* t = e->children[0]; t && t->child_count > 0; t = t->children[0]) n++;
    return n;
}

static void order_ops_init(OrderOps* o, int room) {
    if (room <= ORDER_MAX_OPERANDS) {
        o->ops = o->ops_in;
        o->hoist = o->hoist_in;
        o->cap = ORDER_MAX_OPERANDS;
        return;
    }
    o->ops = (ASTNode**)aether_xrealloc(NULL, sizeof(ASTNode*) * (size_t)room);
    o->hoist = (int*)aether_xrealloc(NULL, sizeof(int) * (size_t)room);
    o->cap = room;
}

static void order_ops_free(OrderOps* o) {
    if (o->ops == o->ops_in) return;
    free(o->ops);
    free(o->hoist);
}

/* Is `base`, indexed, a value the index is evaluated after (#4055): a slice
 * or a string, read whole before its index, as Aether evaluates operands
 * left to right? C left it open: the slice and the index were two arguments
 * of one call (aether_slice_at), and `(w.data as int[])[push(&w)]` read
 * `w.data` after the push on GCC and before it on Clang. A fixed-size array
 * is where it lives and no value to read ahead (order_hoistable). */
static int order_index_base(const ASTNode* base) {
    return base && base->node_type &&
           (type_is_slice(base->node_type) || base->node_type->kind == TYPE_STRING);
}

/* What an assignment's target evaluates before the store, in source order,
 * appended to `ops`: the slice or string it indexes (#4055), then the
 * indexes (`a[i][j] = v` reads `i` then `j`, #2516). A fixed-size array or
 * a field reached on the way is the place itself, not read ahead. */
static int order_target_operands(ASTNode* lhs, ASTNode** ops, int n, int cap) {
    if (!lhs) return n;
    if (lhs->type == AST_ARRAY_ACCESS && lhs->child_count >= 2) {
        if (order_index_base(lhs->children[0])) {
            if (n < cap) ops[n++] = lhs->children[0];
        } else {
            n = order_target_operands(lhs->children[0], ops, n, cap);
        }
        if (n < cap) ops[n++] = lhs->children[1];
    } else if (lhs->type == AST_MEMBER_ACCESS && lhs->child_count > 0) {
        n = order_target_operands(lhs->children[0], ops, n, cap);
    }
    return n;
}

/* Operand `a` added to the `n` in `ops`, a tuple literal as its parts: the
 * slot it goes to takes it part by part, so it is no value a temporary could
 * hold. Held in one, it was written again where it was read, and each call
 * in it ran twice (`f((g(), 1), (h(), 2))`). The new count, or -1 when `ops`
 * is full. */
static int order_add_operand(ASTNode** ops, int n, int cap, ASTNode* a) {
    if (a && a->type == AST_TUPLE_LITERAL) {
        for (int i = 0; n >= 0 && i < a->child_count; i++)
            n = order_add_operand(ops, n, cap, a->children[i]);
        return n;
    }
    if (n == cap) return -1;
    ops[n++] = a;
    return n;
}

static int is_consuming_append(ASTNode* call) {
    return call->type == AST_FUNCTION_CALL && call->value && strcmp(call->value, "append") == 0 &&
           annotation_has_marker(call->annotation, "slice_consumes");
}

/* The operands of a construct whose C spelling leaves their order open: a
 * call's arguments (its receiver among them, a named argument's value in
 * its place), the two sides of a binary operator other than `&&` / `||`
 * (sequenced in C), the slice or string an assignment's target indexes,
 * its indexes and then its value (`arr[i++] = i` stores at the old `i`,
 * #2516; `s[f(&s)] = v` stores into the `s` read before the call, #4055),
 * an element read's slice or string and its index (#4055), a slice's own
 * slice and its bounds, the field values of a struct literal or a
 * message, and a send's target with its message's fields. 0 for anything else, and for a platform `select`, which emits
 * only the value it picks. */
static int order_operands(ASTNode* expr, ASTNode** ops, int cap) {
    int n = 0;
    switch (expr->type) {
        case AST_FUNCTION_CALL:
            if (expr->value && strcmp(expr->value, "select") == 0) return 0;
            /* Slice ownership's intrinsics (slice_own.c) take the place
             * their first argument names, not its value, and order their
             * own operands: a temporary of the place would be grown, set
             * or emptied instead of it (`g.push(make(...))` on a module
             * global grew a copy). */
            if (expr->value && strncmp(expr->value, "__slice_", 8) == 0) return 0;
            /* #3568: an `append` that consumes its slice's place
             * (`slice_consumes`) empties the place itself after it reads
             * `v`: a temporary of the place, read first, was emptied
             * instead, and the place, a cell a closure shares, kept the
             * reference the growth had used, which its next store gave back
             * again. */
            if (is_consuming_append(expr)) return 0;
            for (int k = 0; k < expr->child_count; k++) {
                /* Named arguments stand in parameter order and are
                 * evaluated in the order written (#2850). */
                int i = expr->arg_order && expr->arg_order_count == expr->child_count
                        ? expr->arg_order[k] : k;
                ASTNode* a = expr->children[i];
                if (a && a->type == AST_CLOSURE && a->value &&
                    strcmp(a->value, "trailing") == 0) continue;
                if (a && a->type == AST_NAMED_ARG) a = a->child_count > 0 ? a->children[0] : NULL;
                n = order_add_operand(ops, n, cap, a);
                if (n < 0) return 0;
            }
            return n;
        case AST_BINARY_EXPRESSION:
            if (expr->child_count != 2 || !expr->value ||
                strcmp(expr->value, "&&") == 0 || strcmp(expr->value, "||") == 0) return 0;
            if (is_assignment_op(expr->value)) {
                n = order_target_operands(expr->children[0], ops, 0, cap);
                if (n == 0 || n == cap) return 0;
                ops[n++] = expr->children[1];
                return n;
            }
            ops[0] = expr->children[0];
            ops[1] = expr->children[1];
            return 2;
        case AST_ARRAY_ACCESS:
            /* #4055: an element read, `s[f()]`: the slice or string, then
             * the index. */
            if (expr->child_count < 2 || !order_index_base(expr->children[0])) return 0;
            ops[0] = expr->children[0];
            ops[1] = expr->children[1];
            return 2;
        case AST_SLICE_EXPR:
            /* #4305: `s[f()..g()]`: the slice, then each bound. */
            for (int i = 0; i < expr->child_count; i++)
                if (i > 0 || order_index_base(expr->children[0])) ops[n++] = expr->children[i];
            return n;
        case AST_SEND_FIRE_FORGET:
        case AST_SEND_ASK:
        case AST_STRUCT_LITERAL:
        case AST_MESSAGE_CONSTRUCTOR: {
            ASTNode* fields = expr;
            if (expr->type == AST_SEND_FIRE_FORGET || expr->type == AST_SEND_ASK) {
                if (expr->child_count < 2 || !expr->children[1] ||
                    expr->children[1]->type != AST_MESSAGE_CONSTRUCTOR) return 0;
                ops[n++] = expr->children[0];
                fields = expr->children[1];
            }
            for (int i = 0; i < fields->child_count; i++) {
                ASTNode* fi = fields->children[i];
                if (!fi || (fi->type != AST_ASSIGNMENT && fi->type != AST_FIELD_INIT) ||
                    fi->child_count < 1) continue;
                n = order_add_operand(ops, n, cap, fi->children[0]);
                if (n < 0) return 0;
            }
            return n;
        }
        default:
            return 0;
    }
}

static void order_handover_add(CodeGenerator* gen, ASTNode* node, ASTNode* call, ASTNode* carrier,
                               int kind) {
    g_handover_gen = gen;
    if (g_handover_count >= g_handover_cap) {
        int cap = g_handover_cap ? g_handover_cap * 2 : 8;
        g_handovers = (OrderHandover*)aether_xrealloc(g_handovers, sizeof(OrderHandover) * (size_t)cap);
        g_handover_cap = cap;
    }
    g_handovers[g_handover_count++] =
        (OrderHandover){ node, call, carrier, g_order_count - 1, kind == STRING_FIELD_TAKEN };
}

static void order_bind(ASTNode* node, const char* name) {
    if (g_order_count >= g_order_cap) {
        int cap = g_order_cap ? g_order_cap * 2 : 8;
        ArgDrainSub* bigger = (ArgDrainSub*)realloc(g_order_subs, sizeof(ArgDrainSub) * (size_t)cap);
        if (!bigger) {
            fprintf(stderr, "Fatal: out of memory ordering operands\n");
            exit(1);
        }
        g_order_subs = bigger;
        g_order_cap = cap;
    }
    g_order_subs[g_order_count].node = node;
    g_order_subs[g_order_count].name = strdup(name);
    g_order_subs[g_order_count].held = 0;
    g_order_count++;
}

/* Does C promote a value of Aether type `t` to int wherever it is an
 * operand? An integer type narrower than int (byte, uint8_t, uint16_t,
 * int8_t, int16_t, bool, an enum, a bitstruct over one) is, and so is an
 * int under any alias. */
static int type_promotes_to_int(const Type* t) {
    switch (t->kind) {
        case TYPE_INT: case TYPE_BOOL: case TYPE_BYTE: case TYPE_UINT8: case TYPE_UINT16:
        case TYPE_ENUM:
            return 1;
        case TYPE_BITSTRUCT:
            return !t->element_type || type_promotes_to_int(t->element_type);
        default:
            return 0;
    }
}

/* #2765: the C type an operand's temp is declared with where __auto_type
 * cannot infer it: the type C gives the operand, so the temp holds the
 * value the operation would have read in place. That is the operand's
 * Aether type after C's integer promotions: the checker types `b + b`, `~b`
 * and `-b` on a byte as a byte, which C computes in int, and a temp of the
 * narrow type cut the value (`(b + b) + f()` with b = 200 gave 145, not
 * 401). An operand of a narrow type that is no computation (a variable, a
 * call) holds the same value in an int, and every operator promotes it
 * there anyway. NULL when the operand has no type a declaration can spell
 * (an unresolved type, an array, which the operand decays from). */
static const char* order_c11_type(ASTNode* op) {
    Type* t = op ? op->node_type : NULL;
    while (t && t->kind == TYPE_ISOLATED && t->element_type) t = t->element_type;
    if (!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_VOID || t->kind == TYPE_WILDCARD ||
        (t->kind == TYPE_ARRAY && t->array_size > 0)) return NULL;
    if (type_promotes_to_int(t)) return "int";
    return get_c_type(t);
}

/* Evaluate operand `op` into a fresh temp of sequence `s` and bind it:
 * `_ae_eoN = (op)`, then the separator. */
/* A string local or parameter read: a later operand may store into it, by
 * name (`f(s, s = t)`) or through its address (`f(s, g(&s))`, #4055). */
static int order_string_name_read(const ASTNode* op) {
    return op && op->type == AST_IDENTIFIER && op->value && op->node_type &&
           op->node_type->kind == TYPE_STRING;
}

/* The owning optional, tuple or sum an `if` evaluated ahead gives, or NULL.
 * Its branches make it or read it from a place, which only they know, so its
 * temporary owns it, and what reads the temporary takes a reference of its
 * own (emit_composite_take). A plain temporary's was never given back. */
static Type* order_owned_if(CodeGenerator* gen, ASTNode* op) {
    if (!hoist_ready(gen) || !if_takes_by_branch(op)) return NULL;
    Type* t = op->node_type;
    return own_value_composite(gen, t) && own_type_owns(gen, t) ? t : NULL;
}

/* `if` operand `op`, of owning type `t`, into the temporary `name` that owns
 * it until its statement is done. */
static void order_hoist_owned_if(CodeGenerator* gen, ASTNode* op, Type* t, const char* name) {
    hoist_append_text(gen, cg_internf("%s %s = {0}; ", get_c_type(t), name));
    fprintf(gen->output, "(void)(aether_unwind_track((const void*)&%s, %s), %s(&%s), %s = ", name,
            own_fn(gen, t, "drop_unwind"), own_fn(gen, t, "drop"), name, name);
    emit_composite_take(gen, op, t);
    fprintf(gen->output, ")");
    push_own_drop_carrier(gen, name, t, 0, 0);
}

/* R3: a string read from a place a later operand can store into. */
static int order_holds_string(CodeGenerator* gen, ASTNode* op) {
    return hoist_ready(gen) && (string_reads_place(gen, op) || order_string_name_read(op)) &&
           !module_string_var_read(gen, op);   /* #3522: held by its own read */
}

/* Its read into the temporary `name`, one C expression. */
static void order_hold_string(CodeGenerator* gen, ASTNode* op, const char* name) {
    hoist_declare_null(gen, "const char*", name);
    fprintf(gen->output, "aether_unwind_track_str_place((const void*)&%s, NULL), "
            "aether_heap_str_free(%s), %s = aether_uniform_heap_str((const char*)(",
            name, name, name);
    generate_expression(gen, op);
    fprintf(gen->output, "), 0)");
    push_scoped_temp_free(gen, name);
}

/* #4305: so is a struct, an optional, a sum or a tuple that owns something:
 * read by its bits alone, what it held was released by the later operand's
 * store and read after it (`f(row, set(&row))`). */
static int order_holds_composite(CodeGenerator* gen, ASTNode* op) {
    Type* t = op->node_type;
    if (!hoist_ready(gen) || !t ||
        (t->kind != TYPE_STRUCT && t->kind != TYPE_OPTIONAL && t->kind != TYPE_SUM &&
         t->kind != TYPE_TUPLE) || !own_type_owns(gen, t)) return 0;
    if (op->type == AST_TUPLE_UNWRAP && op->child_count > 0) op = op->children[0];
    return op && (op->type == AST_IDENTIFIER || op->type == AST_MEMBER_ACCESS ||
                  op->type == AST_ARRAY_ACCESS);
}

static void order_hold_composite(CodeGenerator* gen, ASTNode* op, const char* name) {
    Type* t = op->node_type;
    hoist_append_text(gen, cg_internf("%s %s = {0}; ", get_c_type(t), name));
    fprintf(gen->output, "(void)((void)aether_unwind_track((const void*)&%s, %s), %s, %s = (", name,
            own_unwind_fn(gen, t), own_drop_expr(gen, t, name), name);
    generate_expression(gen, op);
    fprintf(gen->output, "), %s)", own_retain_expr(gen, t, name));
    push_own_drop_carrier(gen, name, t, op->line, op->column);
}

/* Operand `op`, read ahead of a later one, into the temporary `name` that
 * holds what it read until the statement is done: one C expression, void, so
 * it stands in a sequence and as a statement. 0, emitting nothing, when
 * nothing counts the value and a plain temporary will do. Every place that
 * evaluates an operand ahead asks here first: one that read it by its bits
 * went on with memory the later operand's store had released. */
static int slice_ahead_reads_place(CodeGenerator* gen, ASTNode* op);

static int order_hold_operand(CodeGenerator* gen, ASTNode* op, const char* name) {
    Type* if_t = order_owned_if(gen, op);
    if (if_t) {
        order_hoist_owned_if(gen, op, if_t, name);
        return 1;
    }
    if (order_holds_composite(gen, op)) {
        order_hold_composite(gen, op, name);
        return 1;
    }
    if (order_holds_string(gen, op)) {
        /* R3: a string read from a place a later operand can store into
         * holds a reference of its own until its statement is done, so
         * the store cannot free what it reads; a statement run again
         * releases the one before. A local is such a place once a later
         * operand writes it or hands a call its address (#4055). */
        fprintf(gen->output, "(void)(");
        order_hold_string(gen, op, name);
        fprintf(gen->output, ")");
        return 1;
    }
    if (slice_ahead_reads_place(gen, op) &&
        !module_slice_var_read(gen, op)) {   /* #3568: held by its own read */
        /* R3, as for a string above (#4055): a slice read ahead of a later
         * operand holds a reference of its own until its statement is done.
         * The later operand may store into the place the slice was read
         * from (`s[f(&s)] = v`, `g(s, f(&s))`), and the store releases the
         * buffer it replaces, which the temporary would go on reading or
         * writing. A view (`p as T[]`) holds no count, so it is read once
         * and not held; a part of one takes none. A value that hands its
         * reference over (a call's, an `or`'s) is its statement's already,
         * or goes on to what takes it: held here too it leaked.
         * The operand is read by its name (order_bind), never as the
         * sequence's value: void, or under GNU C the statement `( ...,
         * _ae_eoN);` is an unused value, an error under clang -Werror
         * (#4085). */
        hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", name, name));
        fprintf(gen->output, "(void)(");
        emit_slice_temp_set_open(gen, name);
        fprintf(gen->output, "aether_slice_copy(");
        generate_expression(gen, op);
        fprintf(gen->output, ")");
        emit_slice_temp_set_close(gen, name);
        fprintf(gen->output, ")");
        push_scoped_slice_free(gen, name);
        return 1;
    }
    return 0;
}

static void order_hoist_operand(CodeGenerator* gen, TempSeq* s, ASTNode* op) {
    const char* name = cg_internf("_ae_eo%d", g_order_counter++);
    if (!order_hold_operand(gen, op, name)) {
        seq_let_named(gen, s, order_c11_type(op), name);
        fprintf(gen->output, "(");
        generate_expression(gen, op);
        fprintf(gen->output, ")");
    }
    seq_next(gen, s);
    order_bind(op, name);
}

/* The same as a statement, ahead of the one `op` belongs to:
 * `T _ae_eoN = (op);`, T inferred (__auto_type) where the compiler can, and
 * the operand's own type elsewhere (#2765). */
static void order_hoist_statement(CodeGenerator* gen, ASTNode* op) {
    const char* name = cg_internf("_ae_eo%d", g_order_counter++);
    if (order_hold_operand(gen, op, name)) {
        fprintf(gen->output, "; ");
    } else {
        const char* c11 = order_c11_type(op);
        if (c11) fprintf(gen->output, "_AE_AUTO(%s) %s = (", c11, name);
        else fprintf(gen->output, "__auto_type %s = (", name);
        generate_expression(gen, op);
        fprintf(gen->output, "); ");
    }
    order_bind(op, name);
}

/* A field read evaluated ahead of `call`, which frees it or keeps it
 * (string_field_handoff_kind, `kind`): handed over in its place in the
 * order, where it is read, to the temporary that holds it until the call
 * (emit_string_field_handover_ahead), so a later operand that stores into
 * the field, or replaces its struct, leaves it alone. An exit taken before
 * the call runs frees it (order_handover_add). */
static void order_hoist_handoff(CodeGenerator* gen, TempSeq* s, ASTNode* op, int kind,
                                ASTNode* call) {
    const char* name = cg_internf("_ae_eo%d", g_order_counter++);
    const char* own = emit_string_field_handover_ahead(gen, op, kind, s, name);
    order_bind(op, name);
    order_handover_add(gen, op, call, push_handover_exit_free(gen, own, name), kind);
}

/* How operand `op` of `call`, a field read, is handed to the callee
 * (string_field_handoff_kind), or 0. Only where arguments and parameters
 * line up one to one: no named argument left (select's) or injected
 * builder context. A trailing block is the last child and no operand, so
 * the arguments before it line up. The operand is found by its place among
 * the arguments, which is its parameter's: operands are listed in the
 * order they are evaluated, which named arguments can make another
 * (#2850). */
static int order_operand_hands_off(CodeGenerator* gen, ASTNode* call, ASTNode* op) {
    if (!call || call->type != AST_FUNCTION_CALL || !call->value ||
        is_builder_func_reg(gen, call->value)) return 0;
    int k = -1;
    for (int i = 0; i < call->child_count; i++) {
        ASTNode* a = call->children[i];
        if (!a || a->type == AST_NAMED_ARG) return 0;
        if (a == op) k = i;
    }
    if (k < 0) return 0;
    ASTNode* a = call->children[k];
    if (a->type == AST_CLOSURE && a->value && strcmp(a->value, "trailing") == 0) return 0;
    int kind = string_field_handoff_kind(gen, call->value, k, a);
    if (!kind && hoist_ready(gen) && field_read_can_hand_off(a) &&
        callee_param_is_string(gen, call->value, k))
        kind = STRING_FIELD_TAKEN;
    return kind;
}

int order_prelude_depth(void) {
    return g_order_count;
}

void order_prelude_end(int depth) {
    while (g_order_count > depth) {
        g_order_count--;
        free(g_order_subs[g_order_count].name);
    }
    while (g_handover_count > 0 && g_handovers[g_handover_count - 1].order_at >= depth) {
        /* A call never written (none takes the binding any more): its
         * exit free goes with it, so no later exit frees what it held. */
        OrderHandover* h = &g_handovers[g_handover_count - 1];
        if (h->carrier) drop_defer(g_handover_gen, h->carrier);
        g_handover_count--;
    }
}

/* #2478: an initializer list (an array literal's `{...}`, the tuple a
 * multi-value `return` builds) leaves the order of its elements open as a
 * call's arguments do, and cannot be wrapped in a statement expression. So
 * the elements a later one conflicts with are evaluated into temps as
 * statements ahead of the declaration, the stores or the `return` the list
 * feeds, bound until the statement ends (generate_statement gives them
 * back). `target` is the array an element-by-element store writes (#2289),
 * or NULL: an element that reads it is evaluated before the first store,
 * so `a = [a[1], a[0]]` swaps. */
void order_prelude_begin(CodeGenerator* gen, ASTNode** list, int count, const char* target) {
    if (!list || count < 1) return;
    OrderOps room;
    int cap = count;
    for (int i = 0; i < count; i++)
        if (list[i] && list[i]->type == AST_TUPLE_LITERAL) cap += order_operand_room(list[i]);
    order_ops_init(&room, cap);
    ASTNode** items = room.ops;
    int n = 0;
    for (int i = 0; i < count; i++) n = order_add_operand(items, n, room.cap, list[i]);
    int* hoist = room.hoist;
    int any = n >= 2 ? order_hoist_set(gen, items, n, hoist) : 0;
    if (n < 2) hoist[0] = 0;
    for (int k = 0; target && k < n; k++) {
        if (order_hoistable(items[k]) && !order_bound(items[k]) &&
            order_mentions(items[k], target)) {
            hoist[k] = 1;
            any = 1;
        }
    }
    if (!any) {
        order_ops_free(&room);
        return;
    }
    for (int k = 0; k < n; k++)
        if (hoist[k]) order_hoist_statement(gen, items[k]);
    order_ops_free(&room);
}

/* The operands one ordered sequence evaluates ahead, in the order it
 * evaluates them, each with the construct it is an operand of (#3574). */
typedef struct {
    ASTNode** op;
    ASTNode** parent;
    int n;
    int cap;
} OrderPlan;

static void order_plan_add(OrderPlan* p, ASTNode* op, ASTNode* parent) {
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 16;
        p->op = (ASTNode**)aether_xrealloc(p->op, sizeof(ASTNode*) * (size_t)p->cap);
        p->parent = (ASTNode**)aether_xrealloc(p->parent, sizeof(ASTNode*) * (size_t)p->cap);
    }
    p->op[p->n] = op;
    p->parent[p->n] = parent;
    p->n++;
}

static ASTNode* g_slice_stmt_inner;

/* Can the operands `op` evaluates ahead go in the sequence of the construct
 * `op` is an operand of? Its own would otherwise be one more statement
 * expression inside that one's (generate_expression, emit_in_operand_order):
 * a chain of `a() + b() + ...` nested one per operator, three brackets each,
 * and Clang refuses C more than 256 deep. Not an operand already evaluated,
 * a send (written as a statement), nor a call generate_expression takes
 * before it orders anything (a store target's, a slice statement
 * temporary's, one returning an array), which orders its own. */
static int order_splices(CodeGenerator* gen, ASTNode* op) {
    if (!op || order_bound(op) || op->type == AST_SEND_FIRE_FORGET) return 0;
    if (op != g_slice_stmt_inner && annotation_has_marker(op->annotation, "slice_stmt_temp") &&
        hoist_ready(gen))
        return 0;
    if (array_value_in_struct(op) && is_sized_array_param(op->node_type) && gen->array_raw != op &&
        hoist_ready(gen))
        return 0;
    if (op->type == AST_FUNCTION_CALL && gen->generating_lvalue) return 0;
    return 1;
}

/* Plan the operands `expr` evaluates ahead (#3574). Each operand's own come
 * first, from as deep as its operands go: every operand order_operands lists
 * is evaluated unconditionally whenever its construct is, so what one of
 * them evaluates ahead runs where the operand would have begun, still after
 * the operands before it, which it does not conflict with or which were
 * evaluated ahead already. Then the operand itself, when a later one
 * conflicts with it. The C of an operator chain, or of calls inside calls,
 * is then one sequence whatever its length. Returns whether `expr` has an
 * operand of its own to evaluate ahead, the condition for a sequence. */
static int order_plan(CodeGenerator* gen, ASTNode* expr, OrderPlan* p) {
    OrderOps room;
    order_ops_init(&room, order_operand_room(expr));
    int n = order_operands(expr, room.ops, room.cap);
    int own = n >= 2 && order_hoist_set(gen, room.ops, n, room.hoist);
    for (int k = 0; k < n; k++) {
        ASTNode* op = room.ops[k];
        if (order_splices(gen, op)) order_plan(gen, op, p);
        if (own && room.hoist[k]) order_plan_add(p, op, expr);
    }
    order_ops_free(&room);
    return own;
}

/* Emit `expr` with the operands a later one conflicts with evaluated first,
 * in source order, into temps it then reads, an ordered sequence (#2765):
 *     ({ __auto_type _ae_eo0 = (i++); f(_ae_eo0, i); })     GCC-compatible
 *     (_ae_eo0 = (i++), f(_ae_eo0, i))                       any other compiler
 * Returns 0, emitting nothing, when no operand needs it. The sequence holds
 * the temps of its operands' operands too (order_plan), so the operands
 * themselves are then written with nothing left to order (#3574). */
static int emit_in_operand_order_in(CodeGenerator* gen, ASTNode* expr, ASTNode** ops, int* hoist,
                                     int room) {
    int n = order_operands(expr, ops, room);
    if (n < 2 || !order_hoist_set(gen, ops, n, hoist)) return 0;
    int saved = g_order_count;
    if (expr->type == AST_SEND_FIRE_FORGET) {
        /* A fire-and-forget send is written as a block, a statement, which
         * no comma expression can hold (#2765): its operands go ahead of it
         * as declarations in a block of their own, typed as an initializer
         * list's are (order_prelude_begin). */
        fprintf(gen->output, "{ ");
        for (int k = 0; k < n; k++)
            if (hoist[k]) order_hoist_statement(gen, ops[k]);
        ASTNode* saved_emitting = g_order_emitting;
        g_order_emitting = expr;
        generate_expression(gen, expr);
        g_order_emitting = saved_emitting;
        fprintf(gen->output, " }\n");   /* a `#line` may follow */
        order_prelude_end(saved);
        return 1;
    }
    OrderPlan plan = { NULL, NULL, 0, 0 };
    order_plan(gen, expr, &plan);
    int typed = 1;
    for (int k = 0; k < plan.n; k++)
        if (!order_operand_hands_off(gen, plan.parent[k], plan.op[k]) &&
            !order_c11_type(plan.op[k]))
            typed = 0;
    /* #4055: an element of a slice is a place, a store's target, `&`'s or
     * `++`'s operand: the sequence gives its address, read through outside
     * it, so the element stays an lvalue. */
    int place = expr->type == AST_ARRAY_ACCESS && expr->child_count > 0 &&
                type_is_slice(expr->children[0]->node_type);
    if (place) fprintf(gen->output, "(*");
    TempSeq s;
    seq_open_ordered(gen, &s, typed);
    for (int k = 0; k < plan.n; k++) {
        ASTNode* op = plan.op[k];
        int kind = order_operand_hands_off(gen, plan.parent[k], op);
        if (kind) order_hoist_handoff(gen, &s, op, kind, plan.parent[k]);
        else order_hoist_operand(gen, &s, op);
    }
    free(plan.op);
    free(plan.parent);
    ASTNode* saved_emitting = g_order_emitting;
    g_order_emitting = expr;
    if (place) fprintf(gen->output, "&(");
    generate_expression(gen, expr);
    if (place) fprintf(gen->output, ")");
    g_order_emitting = saved_emitting;
    seq_close(gen, &s);
    if (place) fprintf(gen->output, ")");
    order_prelude_end(saved);
    return 1;
}

static int emit_in_operand_order(CodeGenerator* gen, ASTNode* expr) {
    if (order_bound(expr)) return 0;   /* emitted as the temp that holds it */
    OrderOps room;
    order_ops_init(&room, order_operand_room(expr));
    int done = emit_in_operand_order_in(gen, expr, room.ops, room.hoist, room.cap);
    order_ops_free(&room);
    return done;
}

/* Index of the last child that must be evaluated into a temp to keep the
 * segments in source order, or -1 when none must. C leaves vararg
 * evaluation order unspecified, so once any segment has a side effect
 * every `${}` segment of the interpolation is hoisted: the impure ones so
 * they run left to right, and the pure ones because a read of `c.n` on
 * either side of `bump(c)` sees a different value depending on which ran
 * first. An all-pure interpolation, or one whose only `${}` segment is
 * the impure one, has no order to observe and stays inline. Heap-call
 * freeing is a separate concern, see interp_segment_is_heap_call.
 *
 * #2478: a write is an effect too. `"${j++} ${j++} ${j}"` printed `1 0 2`:
 * a segment that writes a variable a later segment reads or writes is
 * hoisted, up to the last such segment. */
int interp_order_hoist_boundary(ASTNode* interp) {
    int expr_count = 0, last_expr = -1, impure = 0, last_written = -1;
    for (int i = 0; i < interp->child_count; i++) {
        ASTNode* ch = interp->children[i];
        if (interp_segment_is_text(ch)) continue;
        expr_count++;
        last_expr = i;
        if (codegen_expr_has_side_effects(ch)) impure = 1;
        for (int j = i + 1; j < interp->child_count; j++) {
            ASTNode* later = interp->children[j];
            if (interp_segment_is_text(later)) continue;
            if (order_conflict(NULL, ch, later)) { last_written = i; break; }
        }
    }
    if (!impure && last_written >= 0) return last_written;
    return (impure && expr_count >= 2) ? last_expr : -1;
}

/* The C type a `${expr}` segment's temp is declared with, matching the
 * cast EMIT_INTERP_ARGS applies for the same TypeKind, or NULL for a kind
 * the interpolation has no scalar/string temp shape for (left inline). */
const char* interp_temp_c_type(Type* t) {
    if (!t) return "int";   /* untyped segment: formatted with %d */
    switch (t->kind) {
        case TYPE_STRING:
        case TYPE_PTR:      return "const char*";
        case TYPE_BOOL:
        case TYPE_INT:      return "int";
        case TYPE_INT64:
        case TYPE_DURATION: return "long long";
        case TYPE_UINT32:   return "unsigned int";
        case TYPE_UINT64:   return "unsigned long long";
        case TYPE_FLOAT:    return "double";
        case TYPE_FLOAT32:  return "float";
        case TYPE_LONGDOUBLE: return "long double";
        /* #2813: formatted with %d, read as the int a vararg promotes them
         * to. Left inline, a byte or a uint16 segment was read after a call
         * in a later segment had changed it. */
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_UINT16: case TYPE_ENUM:
            return "int";
        case TYPE_BITSTRUCT:
            return type_promotes_to_int(t) ? "int" : get_c_type(t);
        case TYPE_BITSET:   return "unsigned long long";
        default:            return NULL;
    }
}

/* Emit one `${expr}` segment as a printf vararg: the hoisted temp's name
 * when the segment was evaluated ahead of the call, else the expression
 * itself. */
static void interp_emit_segment(CodeGenerator* gen, ASTNode* ch, const char* hoisted) {
    if (hoisted) fprintf(gen->output, "%s", hoisted);
    else generate_expression(gen, ch);
}

/* Return 1 when `c_func_name` is a stdlib C function that already
 * dispatches on the AetherString magic header internally (via
 * `str_data` / `str_len` in std/string/aether_string.c). Such functions
 * MUST receive the wrapped pointer — unwrapping at the call site
 * defeats their length-aware path and falls back to strlen, which
 * truncates binary content at the first NUL.
 *
 * The list is pragmatic: every stdlib C function whose param is
 * declared `string` accepts both AetherString* and char* via the
 * dispatch helpers. By contrast, user-defined C externs (the
 * primary motivation for #297) typically just `memcpy` /  `strlen`
 * the input and need the unwrapped payload pointer.
 *
 * Maintained as a name-prefix check for now. A cleaner alternative
 * — annotating the extern declaration ("this param expects raw
 * bytes" vs. "this param dispatches") — is deferred until the
 * stdlib settles which extern shapes are part of the public ABI.
 */
static int is_stdlib_string_aware_extern(const char* c_func_name) {
    if (!c_func_name) return 0;
    /* The stdlib's string-aware C functions all live in
     * std/string/aether_string.c and either start with "string_" or
     * "aether_string_". A handful of other stdlib helpers also use
     * str_data/str_len internally (json_*, http_*, fs_*, etc.) — but
     * the safe default is "wrap unless prefix-matched." If a
     * downstream wrapper turns out to need the unwrapped form, the
     * fix is to add it here; if a user-defined function happens to
     * match a prefix and wants the raw form, it can be renamed. */
    /* #3030: string_new_with_length copies a raw buffer as given (the
     * modules hand it C's bytes, which may begin like a string's header),
     * so a `string` argument goes to it as its characters, and a `ptr` one
     * as it is. */
    if (strcmp(c_func_name, "string_new_with_length") == 0) return 0;
    if (strncmp(c_func_name, "string_", 7) == 0) return 1;
    if (strncmp(c_func_name, "aether_string_", 14) == 0) return 1;
    return 0;
}

/* #2210: the arguments of a call through a typed function pointer
 * (`fn(T1, ...) -> R`): a cast local, a `fn(...)` parameter or a struct
 * field. The callee is C, so a `string` parameter is its `const char*` and
 * the argument goes as its bytes through aether_string_data, as a call to
 * an extern passes one. A heap string (interpolated, concatenated, built by
 * a string op) is an AetherString whose header would otherwise reach the
 * callee in place of the characters; aether_string_data yields the payload
 * for either shape. Every other parameter takes the argument as a call
 * through a closure does (emit_closure_argument, #3000): a bare value or
 * `none` into an optional, a variant into a sum, a fixed-size array for a
 * `T[N]`. Written as it was, `h(4)` for an `fn(int?) -> int` passed an int
 * where C wants an ae_opt_int, and `h(none)` an initializer list. */
static void emit_closure_argument(CodeGenerator* gen, ASTNode* arg, Type* pt);

static void generate_fnptr_call_args(CodeGenerator* gen, Type* sig, ASTNode* call, int first) {
    for (int i = first; i < call->child_count; i++) {
        ASTNode* arg = call->children[i];
        if (i > first) fprintf(gen->output, ", ");
        int pi = i - first;
        Type* param = (sig && sig->param_types && pi < sig->param_count)
                      ? sig->param_types[pi] : NULL;
        if (param && param->kind == TYPE_STRING && arg && arg->node_type &&
            (arg->node_type->kind == TYPE_STRING || arg->node_type->kind == TYPE_PTR)) {
            fprintf(gen->output, "aether_string_data(");
            generate_expression(gen, arg);
            fprintf(gen->output, ")");
        } else {
            emit_closure_argument(gen, arg, param);
        }
    }
}

/* A call through a typed fn-pointer local: `((R (*)(T1, T2))(fp))(a, b)`.
 * The local stores a void*, so the cast gives the C compiler the signature
 * the checker recorded for it. The local is spelled as its declaration
 * spelled it (safe_value_name: keyword mangling only). safe_c_name would
 * rename a local called `free` to `ae_free` while its declaration kept
 * `free`, so the emitted C referenced a variable that did not exist. */
/* 1 when a call through a typed C function pointer returns `bool`.
 *
 * An Aether `bool` is a C `int`, so the call is typed `int (*)(...)`, but
 * the function behind the pointer is usually C, and a C `bool` return
 * defines only the low byte of the return register: the upper bytes are
 * whatever was there before. On Windows x64 `is_even(7)` read true that
 * way (#2200). So the call's result is narrowed to that byte and back to
 * 0/1 — `(_Bool)(unsigned char)(call)` — which is also exact for an Aether
 * function in the pointer, whose full-int 0/1 has the same low byte. The
 * value is fixed rather than the pointer type: a `_Bool (*)(...)` type
 * would no longer accept an Aether function's `int (*)(...)` address.
 * Only when the value is used: a narrowed call as a bare statement is a
 * computed-but-unused value, which -Wunused-value (an error under
 * HARDEN=1) rejects, and a discarded result needs no narrowing anyway. */
static int fnptr_returns_bool(Type* sig) {
    return sig && sig->return_type && sig->return_type->kind == TYPE_BOOL;
}

/* #2586: open and close the take of a string a call through a typed fn
 * pointer returns (aether_fnptr_take in the prelude). The mark is cleared
 * after the argument temporaries the drain evaluated and right before the
 * call, so only the callee can leave it. */
static int emit_fnptr_take_open(CodeGenerator* gen, ASTNode* call) {
    if (!fnptr_call_returns_string(gen, call)) return 0;
    fprintf(gen->output, "aether_fnptr_take((aether_fnptr_reset(), ");
    return 1;
}

static void emit_fnptr_take_close(CodeGenerator* gen, int took) {
    if (took) fprintf(gen->output, "))");
}

static void emit_slice_diag_file(CodeGenerator* gen, const ASTNode* n);

/* --null-check. The panic's text, a C string literal, kept for the emission. */
static const char* null_check_text(const char* field, const ASTNode* at) {
    const char* path = at && at->source_file ? codegen_output_path(at->source_file) : "?";
    size_t n = strlen(path), o = 0;
    char* esc = malloc(n * 4 + 1);
    if (!esc) return "\"null_pointer\"";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c == '\\' || c == '"') { esc[o++] = '\\'; esc[o++] = (char)c; }
        else if (c < 0x20 || c == 0x7f) o += (size_t)snprintf(esc + o, 5, "\\%03o", c);
        else esc[o++] = (char)c;
    }
    esc[o] = '\0';
    const char* what = field ? cg_internf("field '%s'", field) : "an element";
    const char* text = cg_internf("\"null_pointer: %s reached through a null pointer at %s:%d:%d\"", what, esc,
                                  at ? at->line : 0, at ? at->column : 0);
    free(esc);
    return text;
}

const char* c_ptr_checked(CodeGenerator* gen, const char* c, const char* field, const ASTNode* at) {
    if (!gen->null_check) return c;
    return cg_internf("AETHER_NN(%s, %s)", c, null_check_text(field, at));
}

void emit_ptr_checked(CodeGenerator* gen, ASTNode* p, const char* field, const ASTNode* at) {
    Type* t = p ? p->node_type : NULL;
    if (!gen->null_check || !t || t->kind != TYPE_PTR || !t->element_type) {
        generate_expression(gen, p);
        return;
    }
    fprintf(gen->output, "((%s)_aether_nn((const void*)(", get_c_type(t));
    generate_expression(gen, p);
    fprintf(gen->output, "), %s))", null_check_text(field, at));
}

/* The same for a slice about to be indexed: only a view with no bound, made
 * of a raw pointer (`p as int[]`), can hold null and pass the index check. */
static void emit_view_checked(CodeGenerator* gen, ASTNode* base, int proven, const ASTNode* at) {
    if (!gen->null_check || proven) {
        generate_expression(gen, base);
        return;
    }
    fprintf(gen->output, "_aether_nn_view(");
    generate_expression(gen, base);
    fprintf(gen->output, ", %s)", null_check_text(NULL, at));
}

/* #3098: the check before a call through a typed function pointer, which
 * panics at the call when `callee` is null instead of jumping to address 0.
 * `callee` is a name or a field path, so reading it again is free. Opens a
 * comma expression the caller ends by naming the callee. */
static void emit_fnptr_null_check(CodeGenerator* gen, const char* callee, ASTNode* call) {
    fprintf(gen->output, "(%s ? (void)0 : aether_panic(\"null_function_call: call through a null function pointer at \" ",
            callee);
    emit_slice_diag_file(gen, call);
    fprintf(gen->output, " \":%d:%d\"), ", call->line, call->column);
}

static void generate_fnptr_local_call(CodeGenerator* gen, Type* sig,
                                      const char* callee, ASTNode* call,
                                      int discarded) {
    const char* ret_c = sig->return_type ? get_c_type(sig->return_type) : "void";
    /* #2586: an owned string argument is freed after the call (R3). */
    ArgDrainWrap ad;
    ad.ret_ct = ret_c;
    ad.ret_type = NULL;
    ad.have_value = strcmp(ret_c, "void") != 0;
    ad.discarded = discarded;
    arg_drain_select(gen, call, 0, NULL, NULL, !ad.have_value || discarded, &ad, ARG_SEL_CALL);
    arg_drain_open(gen, call, &ad);
    int took = emit_fnptr_take_open(gen, call);
    int narrow = !discarded && fnptr_returns_bool(sig);
    if (narrow) fprintf(gen->output, "((_Bool)(unsigned char)(");
    /* #2651: spelled as the declarators spell it (fnptr_c_spelling). */
    emit_fnptr_null_check(gen, callee, call);
    fprintf(gen->output, "(%s)(%s))(", fnptr_c_spelling(sig, NULL), callee);
    generate_fnptr_call_args(gen, sig, call, 0);
    fprintf(gen->output, ")");
    if (narrow) fprintf(gen->output, "))");
    emit_fnptr_take_close(gen, took);
    arg_drain_close(gen, call, &ad);
}

/* #3098: `call(f, args)` where `f` is a typed function pointer an
 * expression other than a name yields (`fs[1]`, `w.h.cb`, `pick()`):
 * evaluated once, through the null check, and cast to its signature. */
static void generate_fnptr_value_call(CodeGenerator* gen, ASTNode* call, int discarded) {
    Type* sig = call->children[0]->node_type;
    const char* ret_c = sig->return_type ? get_c_type(sig->return_type) : "void";
    ArgDrainWrap ad;
    ad.ret_ct = ret_c;
    ad.ret_type = NULL;
    ad.have_value = strcmp(ret_c, "void") != 0;
    ad.discarded = discarded;
    arg_drain_select(gen, call, 1, NULL, NULL, !ad.have_value || discarded, &ad, ARG_SEL_CALL);
    arg_drain_open(gen, call, &ad);
    int took = emit_fnptr_take_open(gen, call);
    int narrow = !discarded && fnptr_returns_bool(sig);
    if (narrow) fprintf(gen->output, "((_Bool)(unsigned char)(");
    fprintf(gen->output, "((%s)_aether_callee_fn((_AeFnPtr)(", fnptr_c_spelling(sig, NULL));
    generate_expression(gen, call->children[0]);
    fprintf(gen->output, "), \"null_function_call: call through a null function pointer at \" ");
    emit_slice_diag_file(gen, call);
    fprintf(gen->output, " \":%d:%d\"))(", call->line, call->column);
    generate_fnptr_call_args(gen, sig, call, 1);
    fprintf(gen->output, ")");
    if (narrow) fprintf(gen->output, "))");
    emit_fnptr_take_close(gen, took);
    arg_drain_close(gen, call, &ad);
}

/* The declaration of `name` inside `n`: a parameter, a local or a closure
 * parameter, carrying the type the checker stamped on it. */
static ASTNode* find_declaration_in(ASTNode* n, const char* name) {
    if (!n) return NULL;
    if ((n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE ||
         n->type == AST_CLOSURE_PARAM) && n->value && strcmp(n->value, name) == 0) {
        return n;
    }
    for (int i = 0; i < n->child_count; i++) {
        ASTNode* found = find_declaration_in(n->children[i], name);
        if (found) return found;
    }
    return NULL;
}

/* #2210: the signature of the function-pointer field `recv.field`, where
 * `recv` is a struct or pointer-to-struct local of the function being
 * emitted (the receiver the checker admitted for a "fnfield_" call). The
 * type is read off the struct definition, as the checker read it; NULL
 * when the receiver's declaration or the field is not found, and the call
 * then passes its arguments as written. */
static Type* fnptr_field_signature(CodeGenerator* gen, const char* recv, const char* field) {
    ASTNode* decl = find_declaration_in(gen->current_function, recv);
    Type* t = decl ? decl->node_type : NULL;
    const char* sname = NULL;
    if (t && t->kind == TYPE_STRUCT) sname = t->struct_name;
    else if (t && t->kind == TYPE_PTR && t->element_type &&
             t->element_type->kind == TYPE_STRUCT) sname = t->element_type->struct_name;
    ASTNode* sdef = sname ? find_struct_definition_by_name(gen->program, sname) : NULL;
    if (!sdef) return NULL;
    for (int i = 0; i < sdef->child_count; i++) {
        ASTNode* f = sdef->children[i];
        if (f && f->value && strcmp(f->value, field) == 0) {
            return is_fnptr_type(f->node_type) ? f->node_type : NULL;
        }
    }
    return NULL;
}

/* #2586: is `call` a call through a typed fn pointer (a local, a
 * parameter, a global or a struct field)? Its arguments are its children
 * from 0 (a field call names its receiver in `value`). Decided from the
 * tree alone, as the analyses that ask (a function's returns and
 * parameters judged from outside its body) run before its locals are
 * registered: the checker stamps a call through a typed fn-pointer local or
 * field. */
int typed_fnptr_call(CodeGenerator* gen, ASTNode* call) {
    if (!call || call->type != AST_FUNCTION_CALL || !call->value) return 0;
    if (call->annotation && (strcmp(call->annotation, "fnptr_local_call") == 0 ||
                             strncmp(call->annotation, "fnfield_", 8) == 0)) return 1;
    if (strcmp(call->value, "call") == 0 && call->child_count > 0 && call->children[0] &&
        is_fnptr_type(call->children[0]->node_type)) return 1;
    Type* sig = lookup_fnptr_global(gen, call->value);
    return sig && sig->kind == TYPE_FUNCTION && sig->is_fnptr;
}

/* #2586: is `call` a call through a typed fn pointer that returns a string?
 * Its result is the caller's: the call takes it (emit_fnptr_take_open), as
 * it is when the callee marked it owned, copied otherwise. The emitters
 * below wrap exactly the calls this says, so the analyses and the C agree. */
int fnptr_call_returns_string(CodeGenerator* gen, ASTNode* call) {
    if (!call || !call->node_type || call->node_type->kind != TYPE_STRING) return 0;
    return typed_fnptr_call(gen, call);
}

/* Translate an Aether integer-literal text into a form C accepts.
 *
 *   0o777   → 0777        (C uses bare leading-zero for octal)
 *   0O777   → 0777
 *   0b1010  → 0xA          (C99 has no binary; transcode to hex,
 *                           ULL suffix when wider than 32 bits so
 *                           the C compiler picks a wide-enough type
 *                           for shifts at width 32+)
 *   0x...   → unchanged    (already valid C)
 *   123     → unchanged    (decimal — the C compiler widens as needed)
 *   18446744073709551615 → ...ULL (a decimal past LLONG_MAX has no C
 *                           type without the suffix; gcc takes it as
 *                           unsigned with a warning, which -Werror
 *                           builds of the generated C turn into an
 *                           error)
 *
 * Returns the translated form (interned), or the original `value` if no
 * translation is needed. An octal literal's digits have no length bound
 * (leading zeros), so the form is never built in a fixed buffer: one that
 * did not fit fell back to the untranslated `0o...`, which is not C (#2539).
 * The previous lexer eagerly decimalised these forms,
 * so this path is new — pre-cherry-pick code never had to worry
 * about it because the literal had been collapsed by the time it
 * reached codegen.
 */
static const char* translate_integer_literal(const char* value) {
    if (!value || !value[0]) return value;
    /* A negative literal is the constant folder's (`(0 - 2147483647) - 1`
     * folds to `-2147483648`); the source has no negative literal. C has
     * none either: `-2147483648` is `-` applied to 2147483648, which does
     * not fit an int, so the expression is a long and `printf("%d", ...)`
     * of it is a -Wformat warning; `-9223372036854775808` is `-` applied
     * to a decimal that fits no signed type, which clang warns is taken as
     * unsigned (-Wimplicitly-unsigned-literal) and gcc as __int128 or
     * unsigned. The two minimums are spelled the way <stdint.h> spells
     * them, every other negative value already has its type. */
    if (value[0] == '-') {
        if (strcmp(value, "-2147483648") == 0) return "(-2147483647 - 1)";
        if (strcmp(value, "-9223372036854775808") == 0) return "(-9223372036854775807LL - 1)";
        return value;
    }
    if (value[0] != '0' || !value[1]) {
        if (value[0] < '1' || value[0] > '9') return value;
        errno = 0;
        char* end = NULL;
        unsigned long long magnitude = strtoull(value, &end, 10);
        if (errno == 0 && end && *end == '\0' && magnitude > (unsigned long long)LLONG_MAX) {
            return cg_internf("%sULL", value);
        }
        return value;
    }
    char p = value[1];
    if (p == 'x' || p == 'X') return value;
    if (p == 'o' || p == 'O') {
        /* 0o777 → 0777. A bare '0' is also valid C octal for zero. */
        return cg_internf("0%s", value + 2);
    }
    if (p == 'b' || p == 'B') {
        /* Walk the binary digits and accumulate into uint64_t, then
         * format as hex. Aether binary literals top out at 64 bits
         * (the wider-uint inference picks UINT64 above that). */
        unsigned long long acc = 0;
        for (const char* q = value + 2; *q; q++) {
            if (*q == '0' || *q == '1') {
                acc = (acc << 1) | (unsigned)(*q - '0');
            } else {
                /* Unexpected char in a binary literal — fall back. */
                return value;
            }
        }
        const char* suffix = (acc > 0xFFFFFFFFULL) ? "ULL" : "";
        return cg_internf("0x%llx%s", acc, suffix);
    }
    return value;
}

/* Is `expr`'s left operand a link of the same operator chain — a binary
 * node whose operator sits at the same C precedence level, on plain
 * numbers? C is left-associative at every binary level, so `a - b - c`
 * already groups as `(a - b) - c` and the link needs no parentheses of
 * its own. Parenthesising it anyway made every link of `x0 + x1 + … + xN`
 * one bracket deeper, and clang stops at 256 (#2071). Numeric only:
 * a bit_set `-`, an optional `==` or a string operand takes a lowering
 * of its own above the generic path. */
static int left_operand_is_chain_link(ASTNode* expr) {
    static const char* const classes[][3] = {
        {"+", "-", NULL}, {"*", "/", "%"}, {"<<", ">>", NULL},
        {"&", NULL, NULL}, {"|", NULL, NULL}, {"^", NULL, NULL},
    };
    ASTNode* left = expr->children[0];
    if (!expr->value || left->type != AST_BINARY_EXPRESSION || !left->value ||
        left->child_count < 2 || !left->node_type) {
        return 0;
    }
    /* #3574: `a && b && c` groups the same way, and neither operator has a
     * lowering of its own: a left link of the same one needs no brackets
     * either. Each one took a pair, and Clang refused a chain of 255. */
    if ((strcmp(expr->value, "&&") == 0 || strcmp(expr->value, "||") == 0) &&
        strcmp(left->value, expr->value) == 0)
        return 1;
    switch (left->node_type->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_FLOAT:
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32:
            break;
        default:
            return 0;
    }
    for (size_t c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
        int parent = 0, child = 0;
        for (int i = 0; i < 3 && classes[c][i]; i++) {
            if (strcmp(expr->value, classes[c][i]) == 0) parent = 1;
            if (strcmp(left->value, classes[c][i]) == 0) child = 1;
        }
        if (parent && child) return 1;
    }
    return 0;
}

/* A link of a left operator chain that its own C may hold in brackets or a
 * call, `expr` with its left operand: a binary operation, not a store, not
 * `&&` or `||` (whose right side runs on the left's say), and not already
 * evaluated. */
static int chain_link(ASTNode* expr) {
    return expr && expr->type == AST_BINARY_EXPRESSION && expr->child_count == 2 &&
           expr->value && expr->children[0] && !is_assignment_op(expr->value) &&
           strcmp(expr->value, "&&") != 0 && strcmp(expr->value, "||") != 0 &&
           !order_bound(expr);
}

/* Links of one chain that each nest the C once past which the chain is
 * written link by link. */
#define CHAIN_NESTING_LINKS 16

/* #3574: a left chain whose links each nest the C once more: a comparison
 * of a comparison (`a < b < c`, which C reads the same unbracketed but
 * warns about), an integer `/`, `%`, `<<` or `>>` (each a checked call or a
 * masked cast around its left operand, #3524), any operation lowered on
 * its own (a bit_set's, a pointer's, a duration's). Two brackets a link and
 * more, and Clang refuses C nested 256 deep: a chain of 128 links did not
 * build. Past CHAIN_NESTING_LINKS such links the chain is one sequence,
 * each link evaluated into a temporary the next reads as its left operand:
 * left to right, each link's checks (a division by zero, MIN / -1) where
 * the link is, before the operands after it. Returns 0, emitting nothing,
 * for a shorter chain, or where no temporary can be declared ahead of the
 * statement. */
static int emit_chain_by_links(CodeGenerator* gen, ASTNode* expr) {
    if (!chain_link(expr) || !hoist_ready(gen)) return 0;
    int links = 0, nesting = 0;
    for (ASTNode* t = expr; chain_link(t); t = t->children[0]) {
        links++;
        if (!left_operand_is_chain_link(t) ||
            int_edge_op_applies(gen, t->value, t->children[0]->node_type, t->children[1],
                                t->node_type))
            nesting++;
    }
    if (nesting <= CHAIN_NESTING_LINKS) return 0;
    ASTNode** spine = (ASTNode**)aether_xrealloc(NULL, sizeof(ASTNode*) * (size_t)links);
    int n = 0;
    for (ASTNode* t = expr; chain_link(t); t = t->children[0]) spine[n++] = t;
    int typed = 1;
    for (int k = 1; k < n; k++)
        if (!order_c11_type(spine[k])) typed = 0;
    int saved = order_prelude_depth();
    TempSeq s;
    seq_open_ordered(gen, &s, typed);
    for (int k = n - 1; k >= 1; k--) {
        const char* name = cg_internf("_ae_eo%d", g_order_counter++);
        seq_let_named(gen, &s, order_c11_type(spine[k]), name);
        fprintf(gen->output, "(");
        generate_expression(gen, spine[k]);
        fprintf(gen->output, ")");
        seq_next(gen, &s);
        order_bind(spine[k], name);
    }
    free(spine);
    generate_expression(gen, expr);
    seq_close(gen, &s);
    order_prelude_end(saved);
    return 1;
}

static int duration_unit_ns_codegen(const char* unit, long long* out) {
    if (!unit || !out) return 0;
    if (strcmp(unit, "ns") == 0) { *out = 1LL; return 1; }
    if (strcmp(unit, "us") == 0) { *out = 1000LL; return 1; }
    if (strcmp(unit, "ms") == 0) { *out = 1000000LL; return 1; }
    if (strcmp(unit, "s") == 0)  { *out = 1000000000LL; return 1; }
    if (strcmp(unit, "m") == 0)  { *out = 60LL * 1000000000LL; return 1; }
    if (strcmp(unit, "h") == 0)  { *out = 60LL * 60LL * 1000000000LL; return 1; }
    if (strcmp(unit, "d") == 0)  { *out = 24LL * 60LL * 60LL * 1000000000LL; return 1; }
    return 0;
}

static long long parse_duration_literal_ns(const char* value) {
    if (!value) return 0;
    const char* p = value;
    long double total = 0.0L;
    while (*p) {
        char* end = NULL;
        long double amount = strtold(p, &end);
        if (end == p) break;
        p = end;
        char unit[3] = {0, 0, 0};
        if ((p[0] == 'n' || p[0] == 'u' || p[0] == 'm') && p[1] == 's') {
            unit[0] = p[0]; unit[1] = p[1]; p += 2;
        } else if (*p == 's' || *p == 'm' || *p == 'h' || *p == 'd') {
            unit[0] = *p; p++;
        } else {
            break;
        }
        long long scale = 0;
        if (!duration_unit_ns_codegen(unit, &scale)) break;
        total += amount * (long double)scale;
    }
    return (long long)total;
}

static long long duration_accessor_scale(const char* field) {
    long long scale = 0;
    return duration_unit_ns_codegen(field, &scale) ? scale : 0;
}

// ---- Closure support ----

// Collect identifiers (reads) referenced in an AST subtree. Does NOT
// collect assignment targets — a name that only appears as an LHS and
// never as an RHS is handled separately by collect_write_targets below.
static int is_local_var(ASTNode* block, const char* name);
static int is_closure_param(ASTNode* closure, const char* name);
static ASTNode* closure_body_block(ASTNode* closure);

/* `_` is the discard binding (`_ = f()`, `a, _ = g()`): it names no storage,
 * so it is never a free variable of a closure. Each `_ = ...` reads like a
 * declaration of `_`, so without this a closure nested in another closure
 * that also discards treated the inner `_ = ...` as a write through to the
 * outer's `_`, captured it, and emitted C that referenced an undeclared `_`. */
static int is_discard_name(const char* name) {
    return name && name[0] == '_' && name[1] == '\0';
}

static void collect_ident_append(const char* name, char*** names, int* count, int* cap) {
    for (int i = 0; i < *count; i++) {
        if (strcmp((*names)[i], name) == 0) return;
    }
    if (*count >= *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *names = aether_xrealloc(*names, *cap * sizeof(char*));
    }
    (*names)[(*count)++] = strdup(name);
}

static void collect_identifiers(ASTNode* node, char*** names, int* count, int* cap) {
    if (!node) return;
    if (node->type == AST_IDENTIFIER && node->value) {
        collect_ident_append(node->value, names, count, cap);
    }
    /* `name op= x` reads and writes `name`, held in node->value rather than
     * an identifier child: without this, a closure whose only use of a
     * variable was `+=` did not capture it. */
    if (node->type == AST_COMPOUND_ASSIGNMENT && node->value) {
        collect_ident_append(node->value, names, count, cap);
    }
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* child = node->children[i];
        if (child && child->type == AST_CLOSURE) {
            /* A nested closure's reads of its OWN params and fresh locals are
             * not free variables of the enclosing closure. Collecting them
             * here made the enclosing closure claim, e.g., a `use(nm)` inside a
             * nested closure that binds `nm = item` as a capture of a
             * same-named binding two levels out, promoting that outer binding
             * and emitting C that referenced an undeclared name. #2189. Gather
             * the nested closure's identifiers, then drop the ones that are its
             * own; a name genuinely free in the nested closure (a capture it
             * takes from here, such as the enclosing closure's param) survives
             * and flows up. */
            char** inner = NULL;
            int inner_n = 0, inner_cap = 0;
            for (int j = 0; j < child->child_count; j++) {
                collect_identifiers(child->children[j], &inner, &inner_n, &inner_cap);
            }
            ASTNode* inner_body = closure_body_block(child);
            for (int k = 0; k < inner_n; k++) {
                if (!is_closure_param(child, inner[k]) &&
                    !(inner_body && is_local_var(inner_body, inner[k]))) {
                    collect_ident_append(inner[k], names, count, cap);
                }
                free(inner[k]);
            }
            free(inner);
        } else {
            collect_identifiers(child, names, count, cap);
        }
    }
}

/* Callee names of the calls in a body (`step(v)` -> "step"), appended to
 * `names` without duplicates; see the capture filter for why they are
 * kept apart from plain identifiers. */
static void collect_callee_names(ASTNode* node, char*** names, int* count, int* cap) {
    if (!node) return;
    if (node->type == AST_FUNCTION_CALL && node->value) {
        int seen = 0;
        for (int i = 0; i < *count; i++) {
            if (strcmp((*names)[i], node->value) == 0) { seen = 1; break; }
        }
        if (!seen) {
            if (*count >= *cap) {
                *cap = *cap ? *cap * 2 : 16;
                *names = aether_xrealloc(*names, *cap * sizeof(char*));
            }
            (*names)[(*count)++] = strdup(node->value);
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        collect_callee_names(node->children[i], names, count, cap);
    }
}

// Collect write-target names (AST_VARIABLE_DECLARATION.value) in a closure
// body, stopping at nested closures. Used by the capture filter so that
// `x = expr` in a closure body — where x never appears on a read side —
// still gets a chance to be classified as a capture if x exists in the
// enclosing scope.
static void collect_write_targets(ASTNode* node, char*** names, int* count, int* cap) {
    if (!node) return;
    if (node->type == AST_CLOSURE) return;  // nested closures have their own scope
    if ((node->type == AST_VARIABLE_DECLARATION || node->type == AST_CONST_DECLARATION) &&
        node->value) {
        for (int i = 0; i < *count; i++) {
            if (strcmp((*names)[i], node->value) == 0) goto skip;
        }
        if (*count >= *cap) {
            *cap = *cap ? *cap * 2 : 8;
            *names = aether_xrealloc(*names, *cap * sizeof(char*));
        }
        (*names)[(*count)++] = strdup(node->value);
    skip:;
    }
    for (int i = 0; i < node->child_count; i++) {
        collect_write_targets(node->children[i], names, count, cap);
    }
}

// The AST_BLOCK body of a closure (its last block child), or NULL.
static ASTNode* closure_body_block(ASTNode* closure) {
    if (!closure) return NULL;
    for (int i = closure->child_count - 1; i >= 0; i--) {
        if (closure->children[i] && closure->children[i]->type == AST_BLOCK) {
            return closure->children[i];
        }
    }
    return NULL;
}

// Check if a name is a closure parameter
static int is_closure_param(ASTNode* closure, const char* name) {
    for (int i = 0; i < closure->child_count; i++) {
        ASTNode* child = closure->children[i];
        if (child && child->type == AST_CLOSURE_PARAM && child->value &&
            strcmp(child->value, name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Return 1 if the subtree reads `name` (as an AST_IDENTIFIER). Does not
// descend into inner closures.
static int subtree_reads(ASTNode* node, const char* name) {
    if (!node || !name) return 0;
    if (node->type == AST_CLOSURE) return 0;
    if (node->type == AST_IDENTIFIER && node->value &&
        strcmp(node->value, name) == 0) {
        return 1;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (subtree_reads(node->children[i], name)) return 1;
    }
    return 0;
}

// Ordered tri-state scan of a closure body for the FIRST occurrence of `name`,
// deciding whether the name is the closure's own fresh local or a capture of a
// same-named enclosing binding. Result codes:
//   FL_FRESH   (1) first occurrence is a WRITE: `name = expr` whose RHS does
//                  not itself read `name` — a fresh local declaration.
//   FL_CAPTURE (2) first occurrence is a READ (including a read inside the RHS
//                  of that same `name = ...` statement, i.e. `name = name+1`) —
//                  the closure consumes an incoming binding, so it is a capture.
//   FL_NONE    (0) `name` does not occur in the body.
//
// The FIRST-occurrence rule is what discriminates the two shapes that a
// write-anywhere test conflates:
//   - `idx = index_of(..)` then `entry = substring(.., idx)` — idx's first
//     occurrence is its own write; the later read is of its fresh local.  FRESH.
//   - `if depth > max_depth { max_depth = depth }` — max_depth is READ (in the
//     condition) before/independent of its write.  CAPTURE, must promote.
// Descends nested if/while blocks (they hoist to the closure's C frame) but
// stops at nested real closures; trailing blocks inline and are traversed.
#define FL_NONE 0
#define FL_FRESH 1
#define FL_CAPTURE 2
/* #2769: a `catch` clause's binding and a match arm's `some(v)` binding
 * declare their name as a local does, for the clause or the arm. */
static int binds_scoped_name(ASTNode* node, const char* name) {
    if (!node || !name) return 0;
    if (node->type == AST_CATCH_CLAUSE)
        return node->value && strcmp(node->value, name) == 0;
    return node->type == AST_PATTERN_VARIABLE && node->value && node->annotation &&
           strcmp(node->annotation, "some_pattern") == 0 && strcmp(node->value, name) == 0;
}

static int first_occurrence_kind(ASTNode* node, const char* name) {
    if (!node) return FL_NONE;
    // A nested real closure is opaque — its own uses of `name` don't count.
    if (node->type == AST_CLOSURE &&
        !(node->value && strcmp(node->value, "trailing") == 0)) {
        return FL_NONE;
    }
    // A declaration statement `name = RHS`: the RHS is evaluated first, so a
    // read of `name` in the RHS is the first occurrence (capture); otherwise
    // this write is the first occurrence (fresh).
    if ((node->type == AST_VARIABLE_DECLARATION || node->type == AST_CONST_DECLARATION) &&
        node->value && strcmp(node->value, name) == 0) {
        for (int c = 0; c < node->child_count; c++) {
            if (subtree_reads(node->children[c], name)) return FL_CAPTURE;
        }
        return FL_FRESH;
    }
    // A bare read of `name`.
    if (node->type == AST_IDENTIFIER && node->value && strcmp(node->value, name) == 0) {
        return FL_CAPTURE;
    }
    // A binding of its own: the closure's local.
    if (binds_scoped_name(node, name)) return FL_FRESH;
    // Otherwise recurse in source order; the first child that resolves wins.
    for (int i = 0; i < node->child_count; i++) {
        int r = first_occurrence_kind(node->children[i], name);
        if (r != FL_NONE) return r;
    }
    return FL_NONE;
}

// Check if `name` is a fresh local of a closure body `block`, scanning the whole
// body scope (nested blocks included). A name is the closure's own local only if
// its FIRST occurrence in the body is a fresh write — a name read as an incoming
// value (even if later written) is a capture, not a fresh local. See
// first_occurrence_kind for the discriminator and why write-anywhere is wrong.
static int is_local_var(ASTNode* block, const char* name) {
    if (!block || !name) return 0;
    return first_occurrence_kind(block, name) == FL_FRESH;
}

/* #2492: the two receive-arm shapes generate_actor_definition lowers to a
 * handler. V2 `Ping(n) -> { ... }` is an AST_RECEIVE_ARM [pattern, body];
 * the V1 shape is an AST_BLOCK holding an AST_MESSAGE_PATTERN whose last
 * child is the body. Each is the scope `__recv_arm_<node>` of the closures
 * in it, and both bind the pattern's names, so every scope query below
 * goes through these. */
static ASTNode* v1_arm_pattern(ASTNode* node) {
    if (!node || node->type != AST_BLOCK) return NULL;
    for (int k = 0; k < node->child_count; k++) {
        if (node->children[k] && node->children[k]->type == AST_MESSAGE_PATTERN) {
            return node->children[k];
        }
    }
    return NULL;
}

static int is_receive_arm_scope(ASTNode* node) {
    return node && (node->type == AST_RECEIVE_ARM || v1_arm_pattern(node));
}

static ASTNode* receive_arm_pattern(ASTNode* arm) {
    if (arm && arm->type == AST_RECEIVE_ARM) {
        return arm->child_count > 0 ? arm->children[0] : NULL;
    }
    return v1_arm_pattern(arm);
}

static ASTNode* receive_arm_body(ASTNode* arm) {
    if (arm && arm->type == AST_RECEIVE_ARM) {
        return arm->child_count > 1 ? arm->children[1] : NULL;
    }
    ASTNode* pattern = v1_arm_pattern(arm);
    ASTNode* last = (pattern && pattern->child_count > 0)
                        ? pattern->children[pattern->child_count - 1] : NULL;
    return (last && last->type == AST_BLOCK) ? last : NULL;
}

/* The AST_PATTERN_FIELD of `arm`'s message pattern that binds `name`
 * (`Ping(n)` binds n, `Ping(n: m)` binds m), or NULL. The handler declares
 * each binding as a C local read from the message (codegen_actor.c), so to
 * a closure in the arm it is a binding of the arm, like a parameter. */
static ASTNode* receive_arm_binding(ASTNode* arm, const char* name) {
    ASTNode* pattern = receive_arm_pattern(arm);
    if (!pattern || pattern->type != AST_MESSAGE_PATTERN || !name) return NULL;
    for (int k = 0; k < pattern->child_count; k++) {
        ASTNode* pf = pattern->children[k];
        if (!pf || pf->type != AST_PATTERN_FIELD || !pf->value) continue;
        const char* bound = pf->value;
        if (pf->child_count > 0 && pf->children[0] &&
            pf->children[0]->type == AST_PATTERN_VARIABLE && pf->children[0]->value) {
            bound = pf->children[0]->value;
        }
        if (strcmp(bound, name) == 0) return pf;
    }
    return NULL;
}

/* The declared type of field `field` of message `msg`, or NULL. */
Type* message_field_type(ASTNode* program, const char* msg, const char* field) {
    if (!program || !msg || !field) return NULL;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* def = program->children[i];
        if (def && def->type == AST_EXPORT_STATEMENT && def->child_count > 0) {
            def = def->children[0];
        }
        if (!def || def->type != AST_MESSAGE_DEFINITION || !def->value ||
            strcmp(def->value, msg) != 0) continue;
        for (int j = 0; j < def->child_count; j++) {
            ASTNode* f = def->children[j];
            if (f && f->type == AST_MESSAGE_FIELD && f->value &&
                strcmp(f->value, field) == 0) {
                return f->node_type;
            }
        }
        return NULL;
    }
    return NULL;
}

// A hoisted closure is its own lexical scope: its params and body locals
// become real C params/locals of `_closure_fn_<id>`, and a closure created
// inside its body captures from THAT C frame, not from the enclosing
// function's. Give each such closure a synthetic scope name — same scheme as
// the receive-arm names above — so `parent_func` can name a closure and the
// declaration lookups below resolve captures against it. Without this, an
// inner closure's captures were looked up in the enclosing *function* (where
// the outer closure's locals do not exist), so nothing was captured and the
// emitted C referenced undeclared names.
static void closure_scope_name(ASTNode* closure, char* buf, size_t n) {
    snprintf(buf, n, "__closure_%p", (void*)closure);
}

// The body of a closure/receive-arm is its last AST_BLOCK child.
static ASTNode* last_block_child(ASTNode* node) {
    if (!node) return NULL;
    for (int i = node->child_count - 1; i >= 0; i--) {
        if (node->children[i] && node->children[i]->type == AST_BLOCK) {
            return node->children[i];
        }
    }
    return NULL;
}

// Is `node` a real (hoisted) closure, as opposed to a trailing block? Trailing
// blocks inline at their call site and so are NOT a scope boundary.
static int is_hoisted_closure(ASTNode* node) {
    return node && node->type == AST_CLOSURE &&
           !(node->value && strcmp(node->value, "trailing") == 0);
}

/* ---- The scopes of closures and receive arms ------------------------------
 *
 * The capture analyses ask which closure a scope name means and which scope
 * a closure sits in, for each capture at each level of nesting. Each answer
 * was a walk of the whole program, so codegen grew as closures times program
 * size (12 of 16 s on an application with some hundreds of closures). One
 * walk answers both, in the program's index. discover_closures starts it
 * afresh, the passes ahead of it having reshaped the tree; a name it lacks
 * is looked for in the tree once more. */
static void scope_index_add(ProgramIndex* ix, ASTNode* node, ASTNode* scope) {
    if (!node) return;
    char name[64];   /* `__recv_arm_<ptr>` / `__closure_<ptr>`: bounded */
    name[0] = '\0';
    if (node->type == AST_CLOSURE) closure_scope_name(node, name, sizeof(name));
    else if (is_receive_arm_scope(node))
        snprintf(name, sizeof(name), "__recv_arm_%p", (void*)node);
    if (name[0] && !strmap_has(&ix->scope_nodes, name)) {
        strmap_put(&ix->scope_nodes, name, node);
        strmap_put(&ix->scope_outers, name, scope);
    }
    if (((node->type == AST_FUNCTION_DEFINITION || node->type == AST_BUILDER_FUNCTION) &&
         node->value) ||
        node->type == AST_MAIN_FUNCTION || is_receive_arm_scope(node) || is_hoisted_closure(node))
        scope = node;
    for (int i = 0; i < node->child_count; i++) scope_index_add(ix, node->children[i], scope);
}

static void scope_index_build(ASTNode* program) {
    ProgramIndex* ix = program_index(program);
    if (!ix) return;
    strmap_free(&ix->scope_nodes);
    strmap_free(&ix->scope_outers);
    scope_index_add(ix, program, NULL);
    ix->scopes_built = 1;
}

/* The closure or receive arm whose scope name is `name`, or NULL. */
static ASTNode* scope_index_node(ASTNode* program, const char* name) {
    ProgramIndex* ix = program_index(program);
    if (!ix || !name) return NULL;
    ASTNode* node = ix->scopes_built ? strmap_get(&ix->scope_nodes, name) : NULL;
    if (node) return node;
    scope_index_build(program);
    return strmap_get(&ix->scope_nodes, name);
}

static ASTNode* find_closure_by_name(ASTNode* program, const char* name) {
    return name && strncmp(name, "__closure_", 10) == 0 ? scope_index_node(program, name) : NULL;
}

/* An actor's message handler is a mini-function to the closure analyses,
 * named `__recv_arm_<ptr>`. */
static ASTNode* find_receive_arm_by_name(ASTNode* program, const char* name) {
    return name && strncmp(name, "__recv_arm_", 11) == 0 ? scope_index_node(program, name) : NULL;
}

/* The name of the scope `closure` sits in, interned, in the vocabulary of
 * `parent_func` everywhere else: a function's name (fn_scope_name, a
 * clause's its own, #2644), "main", `__recv_arm_<ptr>` or `__closure_<ptr>`.
 * NULL when there is none. */
static const char* find_enclosing_scope_name(ASTNode* program, ASTNode* closure) {
    char name[64];
    closure_scope_name(closure, name, sizeof(name));
    if (!scope_index_node(program, name)) return NULL;
    ASTNode* scope = strmap_get(&program_index(program)->scope_outers, name);
    if (!scope) return NULL;
    if (scope->type == AST_MAIN_FUNCTION) return cg_intern("main");
    if (scope->type == AST_FUNCTION_DEFINITION || scope->type == AST_BUILDER_FUNCTION)
        return fn_scope_name(program, scope);
    if (is_hoisted_closure(scope)) {
        closure_scope_name(scope, name, sizeof(name));
        return cg_intern(name);
    }
    return cg_internf("__recv_arm_%p", (void*)scope);
}

/* #2130: the fn-pointer registry is per C function, and a closure body
 * is emitted in its own pass, after every function. Rebuild the registry
 * a closure's body sees from the scopes it sits in: every fn-typed
 * parameter and fn-typed local of the enclosing closures and of the
 * function / main / receive handler at the top of the chain, so a call
 * through a captured `step: fn(int) -> int` still lowers through its
 * type. Walks the whole body of each level (a name is one variable per
 * function; a nested closure's own parameters would only shadow, and
 * are registered again when that closure's body is emitted). */
static void register_fnptr_decls_in(CodeGenerator* gen, ASTNode* n) {
    if (!n) return;
    if ((n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE ||
         n->type == AST_CLOSURE_PARAM) && n->value) {
        Type* sig = NULL;
        if (is_fnptr_type(n->node_type)) sig = n->node_type;
        else if (n->child_count > 0 && n->children[0] &&
                 n->children[0]->type == AST_PTR_AS_FN_CAST &&
                 is_fnptr_type(n->children[0]->node_type)) sig = n->children[0]->node_type;
        if (sig) register_fnptr_local(gen, n->value, sig);
    }
    /* #2633: a receive arm's binding of a typed fn-pointer message field,
     * typed by the message definition (the handler registers it the same
     * way, codegen_actor.c). */
    if (n->type == AST_MESSAGE_PATTERN && n->value) {
        for (int k = 0; k < n->child_count; k++) {
            ASTNode* pf = n->children[k];
            if (!pf || pf->type != AST_PATTERN_FIELD || !pf->value) continue;
            const char* bound = pf->value;
            if (pf->child_count > 0 && pf->children[0] &&
                pf->children[0]->type == AST_PATTERN_VARIABLE && pf->children[0]->value)
                bound = pf->children[0]->value;
            Type* fsig = message_field_type(gen->program, n->value, pf->value);
            if (is_fnptr_type(fsig)) register_fnptr_local(gen, bound, fsig);
        }
    }
    for (int i = 0; i < n->child_count; i++) register_fnptr_decls_in(gen, n->children[i]);
}

static ASTNode* find_scope_node_by_name(ASTNode* program, const char* scope) {
    if (!program || !scope) return NULL;
    if (strncmp(scope, "__closure_", 10) == 0) return find_closure_by_name(program, scope);
    if (strncmp(scope, "__recv_arm_", 11) == 0) return find_receive_arm_by_name(program, scope);
    if (strncmp(scope, "__clause_", 9) == 0) return find_clause_by_scope_name(program, scope);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* top = program->children[i];
        if (!top) continue;
        if (strcmp(scope, "main") == 0 && top->type == AST_MAIN_FUNCTION) return top;
        if ((top->type == AST_FUNCTION_DEFINITION || top->type == AST_BUILDER_FUNCTION) &&
            top->value && strcmp(top->value, scope) == 0) return top;
        if (top->type == AST_EXPORT_STATEMENT && top->child_count > 0 && top->children[0] &&
            top->children[0]->type == AST_FUNCTION_DEFINITION && top->children[0]->value &&
            strcmp(top->children[0]->value, scope) == 0) return top->children[0];
    }
    return NULL;
}

static void restore_fnptr_scope_for_closure(CodeGenerator* gen, const char* parent_func) {
    clear_fnptr_locals(gen);
    const char* cur = parent_func;
    for (int depth = 0; cur && depth < 16; depth++) {
        ASTNode* owner = find_scope_node_by_name(gen->program, cur);
        if (!owner) break;
        register_fnptr_decls_in(gen, owner);
        if (strncmp(cur, "__closure_", 10) != 0) break;   /* reached the function */
        cur = find_enclosing_scope_name(gen->program, owner);
    }
}

/* #2755: the scope that declares the promoted variable `name` seen from
 * `scope` (a scope name, as parent_func spells one): a closure that
 * captures the name reaches its parent's cell, so the walk climbs through
 * each such closure to the closure, function, `main` or receive arm whose
 * own variable it is, and *body is set to that scope's body. NULL when the
 * scope is not found. */
ASTNode* promoted_cell_declaring_scope(CodeGenerator* gen, const char* scope, const char* name,
                                       ASTNode** body) {
    *body = NULL;
    if (!gen || !gen->program || !name) return NULL;
    for (int depth = 0; scope && depth < 64; depth++) {
        if (strncmp(scope, "__closure_", 10) != 0) {
            ASTNode* node = find_scope_node_by_name(gen->program, scope);
            *body = is_receive_arm_scope(node) ? receive_arm_body(node) : last_block_child(node);
            return node;
        }
        int ci = 0;
        char nm[64];
        for (; ci < gen->closure_count; ci++) {
            closure_scope_name(gen->closures[ci].closure_node, nm, sizeof(nm));
            if (strcmp(nm, scope) == 0) break;
        }
        if (ci == gen->closure_count) return NULL;
        int captured = 0;
        for (int k = 0; k < gen->closures[ci].capture_count; k++) {
            if (gen->closures[ci].captures[k] &&
                strcmp(gen->closures[ci].captures[k], name) == 0) { captured = 1; break; }
        }
        if (!captured) {
            *body = last_block_child(gen->closures[ci].closure_node);
            return gen->closures[ci].closure_node;
        }
        scope = gen->closures[ci].parent_func;
    }
    return NULL;
}

// Forward declaration — subtree_declares is defined below but used here
// to recurse through trailing-block closures while stopping at real
// closures.
static int subtree_declares(ASTNode* node, const char* var_name);

// Does `target` sit anywhere under `node`?
static int subtree_contains(ASTNode* node, ASTNode* target) {
    if (!node) return 0;
    if (node == target) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (subtree_contains(node->children[i], target)) return 1;
    }
    return 0;
}

/* Does statement `s` declare `var_name`: `name = v`, a constant, or a slot
 * of a tuple destructure `a, name = f()` (#2762)? The destructure's slots
 * are its children before the value; missed, a closure's own `a, b = g()`
 * found no binding of `a` before it and declared fresh locals, so the
 * outer `a` and `b` a destructure had bound never changed. */
static int declares_name(ASTNode* s, const char* var_name) {
    if (!s) return 0;
    if (s->type == AST_TUPLE_DESTRUCTURE) {
        for (int i = 0; i + 1 < s->child_count; i++) {
            if (declares_name(s->children[i], var_name)) return 1;
        }
        return 0;
    }
    return (s->type == AST_VARIABLE_DECLARATION || s->type == AST_CONST_DECLARATION) &&
           s->value && strcmp(s->value, var_name) == 0;
}

static int visible_decl_line_on_path(ASTNode* s, const char* var_name, ASTNode* viewer);

typedef struct { const char* name; ASTNode* decl; } HoistNameHunt;

static void hoist_name_hunt(ASTNode* decl, void* user) {
    HoistNameHunt* h = (HoistNameHunt*)user;
    if (!h->decl && decl && decl->value && strcmp(decl->value, h->name) == 0) h->decl = decl;
}

/* #2901: the binding of `var_name` that statement `s` declares in the
 * block it stands in, because codegen hoists the name out of `s`
 * (analysis/hoist.h): every arm of an if/else, a switch with a default or
 * a covering match binds it (hoist_common_decl_names), or a while body
 * binds it (hoist_loop_decls). NULL for none. The C variable is then the
 * block's, so a closure after that binding that writes the name writes
 * it, as it does a name the block binds itself. */
static ASTNode* stmt_hoisted_decl(ASTNode* s, const char* var_name) {
    if (!s || !var_name) return NULL;
    if (s->type == AST_WHILE_LOOP) {
        HoistNameHunt h = { var_name, NULL };
        if (s->child_count > 1) hoist_loop_decls(s->children[1], hoist_name_hunt, &h);
        return h.decl;
    }
    const HoistNames* h = hoist_common_hoists(s);
    return hoist_names_decl(h, hoist_names_find(h, var_name));
}

// The line of the first declaration of `var_name` that is VISIBLE from
// `viewer` (a closure node) in `block`, or INT_MAX if there is none: one of
// its statements, or one in a block on the way from it down to `viewer` (a
// `while`, `for` or `if` body, a `match` arm, a trailing block), which is the
// closure's own enclosing scope. A block that does not hold `viewer` is a
// sibling: a declaration in it, in another loop or branch body or in a
// sibling trailing block (`grid() { ... }`, which inlines at its call site as
// a C `{ ... }` block), shares the name by coincidence and is skipped. #2189:
// treating every trailing block as transparent compiled a closure's own
// `ml = ...` as a capture of the `ml` a sibling `describe` block had
// declared, and the generated C referenced a name that had gone out of
// scope. #2659: the blocks holding `viewer` were skipped as well, except a
// trailing one, so `c = 0; f = || { c = 5 }` in a loop body or a branch gave
// the closure a fresh `c` of its own and the loop's `c` never changed (a
// closure that also read `c` captured it, through the read path).
static int visible_decl_line(ASTNode* block, const char* var_name, ASTNode* viewer) {
    if (!block) return INT_MAX;
    for (int k = 0; k < block->child_count; k++) {
        ASTNode* s = block->children[k];
        if (!s) continue;
        if (declares_name(s, var_name)) return s->line;
        /* #2901: a name hoisted out of a statement that does not hold the
         * closure is the block's too, from its binding on. */
        if (s != viewer && !subtree_contains(s, viewer)) {
            ASTNode* hd = stmt_hoisted_decl(s, var_name);
            if (hd) return hd->line;
        }
        if (s != viewer && !is_hoisted_closure(s) && subtree_contains(s, viewer)) {
            int inner = visible_decl_line_on_path(s, var_name, viewer);
            if (inner != INT_MAX) return inner;
        }
    }
    return INT_MAX;
}

// The part of statement `s` (which holds `viewer`) on the way down to it: the
// block holding `viewer`, scanned as a scope, or a declaration that comes
// before it among `s`'s own parts (a C-style `for`'s initialiser). Another
// hoisted closure is a scope of its own, reached through its scope name.
static int visible_decl_line_on_path(ASTNode* s, const char* var_name, ASTNode* viewer) {
    for (int i = 0; i < s->child_count; i++) {
        ASTNode* c = s->children[i];
        if (!c || c == viewer || is_hoisted_closure(c)) continue;
        if (c->type == AST_BLOCK) {
            if (subtree_contains(c, viewer)) return visible_decl_line(c, var_name, viewer);
            continue;
        }
        if (declares_name(c, var_name)) return c->line;
        if (subtree_contains(c, viewer)) return visible_decl_line_on_path(c, var_name, viewer);
    }
    return INT_MAX;
}

// Where, in the scope named `func_name` (main / a function / a hoisted closure
// / a receive arm), is `var_name` bound as seen from `viewer`, a closure that
// sits in that scope? Returns 0 for a parameter, the declaration's line for a
// local visible from `viewer` (see visible_decl_line), and INT_MAX when the
// scope binds no such name. A hoisted closure's scope chains up to its
// enclosing scope, with that closure as the new viewer, so an inner closure
// sees a binding declared in an outer closure or in the function two levels
// out, and its position there. The caller compares the result against the
// viewer's own line: only a binding that precedes the closure is one it
// mutates through (#2189).
static int enclosing_decl_line(ASTNode* program, const char* func_name,
                               const char* var_name, ASTNode* viewer) {
    if (!program || !func_name || !var_name) return INT_MAX;
    if (strncmp(func_name, "__closure_", 10) == 0) {
        ASTNode* c = find_closure_by_name(program, func_name);
        if (!c) return INT_MAX;
        if (is_closure_param(c, var_name)) return 0;
        int here = visible_decl_line(last_block_child(c), var_name, viewer);
        if (here != INT_MAX) return here;
        const char* outer = find_enclosing_scope_name(program, c);
        if (outer) return enclosing_decl_line(program, outer, var_name, c);
        return INT_MAX;
    }
    // Actor receive arms use synthetic function names `__recv_arm_<ptr>`.
    // A name the message pattern binds precedes the whole body, as a
    // parameter does (#2492).
    if (strncmp(func_name, "__recv_arm_", 11) == 0) {
        ASTNode* arm = find_receive_arm_by_name(program, func_name);
        if (!arm) return INT_MAX;
        if (receive_arm_binding(arm, var_name)) return 0;
        ASTNode* body = receive_arm_body(arm);
        if (!body || body->type != AST_BLOCK) return INT_MAX;
        return visible_decl_line(body, var_name, viewer);
    }
    /* A clause of a set is a scope of its own (#2644). */
    ASTNode* clause = find_clause_by_scope_name(program, func_name);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* top = program->children[i];
        if (!top) continue;
        int matches = clause ? top == clause :
            (strcmp(func_name, "main") == 0 && top->type == AST_MAIN_FUNCTION) ||
            ((top->type == AST_FUNCTION_DEFINITION || top->type == AST_BUILDER_FUNCTION) &&
             top->value && strcmp(top->value, func_name) == 0);
        if (!matches) continue;
        // Parameters count as bindings that precede everything in the body
        // (main has no declared params).
        if (top->type != AST_MAIN_FUNCTION) {
            for (int j = 0; j < top->child_count; j++) {
                ASTNode* p = top->children[j];
                if (p && p->type == AST_PATTERN_VARIABLE && p->value &&
                    strcmp(p->value, var_name) == 0) {
                    return 0;
                }
            }
        }
        for (int j = 0; j < top->child_count; j++) {
            ASTNode* body = top->children[j];
            if (body && body->type == AST_BLOCK) {
                int line = visible_decl_line(body, var_name, viewer);
                if (line != INT_MAX) return line;
                /* #2901: a name first bound in one arm of a top-level if,
                 * switch or match and read after it is declared at the top
                 * of the function (hoist_if_branch_vars): visible from its
                 * first binding on. */
                const HoistNames* h = hoist_if_branch_hoists(body);
                ASTNode* first = hoist_names_decl(h, hoist_names_find(h, var_name));
                if (first && !subtree_contains(first, viewer)) return first->line;
                return INT_MAX;
            }
        }
        return INT_MAX;
    }
    return INT_MAX;
}

// Recursively scan an AST subtree for a declaration whose value matches
// `var_name`. Stops descending into AST_CLOSURE nodes — their locals belong
// to an inner scope, not the enclosing function's.
static int subtree_declares(ASTNode* node, const char* var_name) {
    if (!node) return 0;
    // Stop at real closures — their locals don't belong to the enclosing
    // function. But trailing-block closures (value == "trailing") are
    // inlined at the call site, so they DO contribute declarations to
    // the enclosing function's scope and must be traversed.
    if (node->type == AST_CLOSURE &&
        !(node->value && strcmp(node->value, "trailing") == 0)) {
        return 0;
    }
    if ((node->type == AST_VARIABLE_DECLARATION || node->type == AST_CONST_DECLARATION) &&
        node->value && strcmp(node->value, var_name) == 0) {
        return 1;
    }
    /* A closure in a `catch` handler or a `some(v)` arm captures the
     * binding as it captures any local (#2769): it was missed, so the
     * closure's C body read an undeclared name. */
    if (binds_scoped_name(node, var_name)) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (subtree_declares(node->children[i], var_name)) return 1;
    }
    return 0;
}

// Does the named function define or declare `var_name` (as a parameter or
// local). Used to distinguish captures (names from an enclosing scope) from
// fresh locals that happen to share a name. Scans nested blocks (for loops,
// if/else bodies) but does not descend into inner closures.
static ASTNode* find_enclosing_actor(ASTNode* root, ASTNode* arm_node);

/* #2890: the `state` declaration of `name` in the actor whose receive arm
 * is `arm`, or NULL. A closure made in the arm reads it as a capture: the
 * env takes the state's value when the closure is made (capture_source
 * spells it `self->name` there), as it takes a local's. Writing it is
 * refused (validate_closure_state_mutations, L4). */
static ASTNode* receive_arm_state_decl(ASTNode* program, ASTNode* arm, const char* name) {
    ASTNode* actor = find_enclosing_actor(program, arm);
    for (int i = 0; actor && name && i < actor->child_count; i++) {
        ASTNode* c = actor->children[i];
        if (c && c->type == AST_STATE_DECLARATION && c->value && strcmp(c->value, name) == 0)
            return c;
    }
    return NULL;
}

static int is_declared_in_function(ASTNode* program, const char* func_name, const char* var_name) {
    if (!program || !func_name || !var_name) return 0;
    if (strncmp(func_name, "__closure_", 10) == 0) {
        ASTNode* c = find_closure_by_name(program, func_name);
        if (!c) return 0;
        if (is_closure_param(c, var_name)) return 1;
        if (subtree_declares(last_block_child(c), var_name)) return 1;
        // Not local to the outer closure — but a name the OUTER closure
        // captures is live in its C frame (prologue alias `T name = _ae_env->
        // name;`), so an inner closure can and must re-capture it. Chain up
        // to the outer closure's own scope: this is what makes a capture
        // transit an arbitrarily deep closure nest, one env hop per level.
        const char* outer = find_enclosing_scope_name(program, c);
        if (outer) return is_declared_in_function(program, outer, var_name);
        return 0;
    }
    if (strncmp(func_name, "__recv_arm_", 11) == 0) {
        ASTNode* arm = find_receive_arm_by_name(program, func_name);
        if (!arm) return 0;
        /* #2492: the message pattern's bindings are the arm's, declared at
         * the top of the handler. They were not counted, so a closure in
         * the arm did not capture `n` from `Ping(n)` and its body read an
         * undeclared `n`. */
        if (receive_arm_binding(arm, var_name)) return 1;
        /* #2890: so is the actor's state: a closure that read it captured
         * nothing, and its body read an undeclared name. */
        if (receive_arm_state_decl(program, arm, var_name)) return 1;
        ASTNode* body = receive_arm_body(arm);
        if (!body) return 0;
        return subtree_declares(body, var_name);
    }
    /* A clause of a set is a scope of its own (#2644). */
    ASTNode* clause = find_clause_by_scope_name(program, func_name);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* top = program->children[i];
        if (!top) continue;
        int matches = 0;
        if (clause) {
            matches = top == clause;
        } else if (strcmp(func_name, "main") == 0 && top->type == AST_MAIN_FUNCTION) {
            matches = 1;
        } else if ((top->type == AST_FUNCTION_DEFINITION || top->type == AST_BUILDER_FUNCTION) &&
                   top->value && strcmp(top->value, func_name) == 0) {
            matches = 1;
        }
        if (!matches) continue;
        // Parameters (skip for main — main has no declared params).
        if (top->type != AST_MAIN_FUNCTION) {
            for (int j = 0; j < top->child_count; j++) {
                ASTNode* p = top->children[j];
                if (p && p->type == AST_PATTERN_VARIABLE && p->value &&
                    strcmp(p->value, var_name) == 0) {
                    return 1;
                }
            }
        }
        // Declarations anywhere in the function's body, including nested
        // blocks, but not inside inner closures.
        for (int j = 0; j < top->child_count; j++) {
            ASTNode* body = top->children[j];
            if (!body || body->type != AST_BLOCK) continue;
            if (subtree_declares(body, var_name)) return 1;
        }
        return 0; // Matched function but name not found — definitely not declared here.
    }
    return 0;
}

// Walk subtree and return the expression of the first return statement
// carrying a non-print value. Does not descend into inner closures; a
// trailing block's returns are the walked function's (#2766), as in every
// walk here over a function's returns.
static ASTNode* find_first_return_expr(ASTNode* node);

/* #2501: the first return statement under `node` that carries a value, not
 * looking into nested closures (find_first_return_expr's walk). */
static ASTNode* find_first_value_return(ASTNode* node) {
    if (!node || ast_is_own_function(node)) return NULL;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 0 &&
        node->children[0] && node->children[0]->type != AST_PRINT_STATEMENT) {
        return node;
    }
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* found = find_first_value_return(node->children[i]);
        if (found) return found;
    }
    return NULL;
}

/* #2501: the tuple a closure returns when its first value return is a
 * multi-value one, built from the returned expressions' types (the caller
 * frees it), or NULL. The typechecker types a call of the closure the same
 * way (closure_literal_result_type). */
static Type* closure_tuple_return_type(ASTNode* closure) {
    ASTNode* body = NULL;
    for (int i = closure ? closure->child_count - 1 : -1; i >= 0; i--) {
        if (closure->children[i] && closure->children[i]->type == AST_BLOCK) {
            body = closure->children[i];
            break;
        }
    }
    ASTNode* ret = find_first_value_return(body);
    if (!ret || ret->child_count < 2) return NULL;
    Type* t = create_type(TYPE_TUPLE);
    t->tuple_count = ret->child_count;
    t->tuple_types = malloc((size_t)ret->child_count * sizeof(Type*));
    for (int j = 0; j < ret->child_count; j++) {
        Type* et = ret->children[j] ? ret->children[j]->node_type : NULL;
        t->tuple_types[j] = (et && et->kind != TYPE_UNKNOWN) ? clone_type(et) : create_type(TYPE_INT);
    }
    return t;
}

/* A tuple's C name lives in get_c_type's rotating buffers; a closure's
 * return type is held across other get_c_type calls, so keep one copy. */
static const char* closure_tuple_c_name(Type* t) {
    static char** names = NULL;
    static int count = 0;
    const char* nm = get_c_type(t);
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], nm) == 0) return names[i];
    }
    names = aether_xrealloc(names, (size_t)(count + 1) * sizeof(char*));
    names[count] = strdup(nm);
    return names[count++];
}

/* The closure every `return` under `node` gives, as a variable of `scope`
 * bound to one literal (closure_var_id): its id; -1 when two returns give
 * different ones or one gives anything else; `seen` (-2 for none yet) when
 * there is no return. Nested functions and closures are not walked. */
static int returns_one_closure(CodeGenerator* gen, ASTNode* node, const char* scope, int seen) {
    if (!node || seen == -1 || ast_is_own_function(node)) return seen;
    if (node->type == AST_RETURN_STATEMENT) {
        ASTNode* v = node->child_count == 1 ? node->children[0] : NULL;
        int id = !v ? -1
                 : v->type == AST_CLOSURE && v->value ? atoi(v->value)
                 : v->type == AST_IDENTIFIER && v->value ? closure_var_id(gen, scope, v->value)
                 : -1;
        return (id < 0 || (seen >= 0 && seen != id)) ? -1 : id;
    }
    for (int i = 0; i < node->child_count; i++) seen = returns_one_closure(gen, node->children[i], scope, seen);
    return seen;
}

static ASTNode* find_first_return_expr(ASTNode* node) {
    if (!node) return NULL;
    if (ast_is_own_function(node)) return NULL;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 0 &&
        node->children[0] && node->children[0]->type != AST_PRINT_STATEMENT) {
        return node->children[0];
    }
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* found = find_first_return_expr(node->children[i]);
        if (found) return found;
    }
    return NULL;
}

/* Does ANY return site under `node` (not descending into nested closures)
 * carry a `string`-typed expression?
 *
 * resolve_closure_return_type picks the closure's C return type from its
 * FIRST return, which is the right type for the signature only when every
 * return agrees. A closure that returns `string.from_int(x)` on one path and
 * a struct's string field on another is typed by the first: `void*` (the
 * builtin is declared `-> ptr`), so it is not a "string closure" and none of
 * its returns get the uniform-heap wrap of #2054 — while its caller, a
 * `-> string` function returning `cb(...)`, takes ownership of whatever
 * comes back and frees it. The field-returning path handed over a literal,
 * and the caller free()d it (aether-ui's table cell callback, every row;
 * a heap-corruption abort on macOS and Windows). Any string-typed return
 * makes the closure a string closure, so every path is wrapped. */
static int any_return_is_string(ASTNode* node) {
    if (!node) return 0;
    if (ast_is_own_function(node)) return 0;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 0 &&
        node->children[0] && node->children[0]->type != AST_PRINT_STATEMENT) {
        ASTNode* e = node->children[0];
        if (e->node_type && e->node_type->kind == TYPE_STRING) return 1;
        return 0;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (any_return_is_string(node->children[i])) return 1;
    }
    return 0;
}

// Return 1 if any AST_VARIABLE_DECLARATION node under `node` assigns to
// `name` (i.e., appears as its `value`). Used by closure codegen to detect
// which captures are mutated inside the body — those captures cannot use
// the read-only alias prologue and must route writes through _ae_env->.
/* The variable a field or element write goes through: `p` for `p.x`,
 * `p.a.b`, `arr[i]` and `p.xs[i].y`; NULL for a bare name or any other
 * shape. */
static const char* write_through_root(ASTNode* lhs) {
    if (!lhs || (lhs->type != AST_MEMBER_ACCESS && lhs->type != AST_ARRAY_ACCESS)) return NULL;
    while (lhs) {
        if (lhs->type == AST_IDENTIFIER) return lhs->value;
        if ((lhs->type == AST_MEMBER_ACCESS || lhs->type == AST_ARRAY_ACCESS) &&
            lhs->child_count > 0) {
            lhs = lhs->children[0];
            continue;
        }
        return NULL;
    }
    return NULL;
}

static int is_assignment_op(const char* op) {
    if (!op || !op[0]) return 0;
    if (op[0] == '=' && op[1] == '\0') return 1;
    if (op[1] == '=' && op[2] == '\0' &&
        strchr("+-*/%&|^", op[0]) != NULL) return 1;
    if ((strcmp(op, "<<=") == 0) || (strcmp(op, ">>=") == 0)) return 1;
    return 0;
}

/* True when `node` writes a field or an element through `name`: `p.x = v`,
 * `p.x += v`, `p.inner.y *= 3`, `b.vals[i] = v`, `p.x++` (#2458). For a
 * struct held by value that changes the variable itself, so a closure doing
 * it needs the shared cell a bare `p = ...` gets; through a pointer it
 * changes the pointee, which is shared already (compute_promoted_captures). */
static int is_written_through(ASTNode* node, const char* name) {
    if (!node) return 0;
    ASTNode* target = NULL;
    if ((node->type == AST_BINARY_EXPRESSION && is_assignment_op(node->value)) ||
        node->type == AST_ASSIGNMENT) {
        target = node->child_count >= 1 ? node->children[0] : NULL;
    } else if (node->type == AST_UNARY_EXPRESSION && node->value && node->child_count == 1 &&
               (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0)) {
        target = node->children[0];
    }
    const char* root = write_through_root(target);
    if (root && strcmp(root, name) == 0) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (is_written_through(node->children[i], name)) return 1;
    }
    return 0;
}

static int is_assigned_to(ASTNode* node, const char* name) {
    if (!node) return 0;
    if (node->type == AST_VARIABLE_DECLARATION && node->value &&
        strcmp(node->value, name) == 0) {
        return 1;
    }
    /* `name op= x` writes `name` too; its target is node->value. */
    if (node->type == AST_COMPOUND_ASSIGNMENT && node->value &&
        strcmp(node->value, name) == 0) {
        return 1;
    }
    /* `name++` / `--name` writes `name` as much as `name += 1` does (#2457). */
    if (node->type == AST_UNARY_EXPRESSION && node->value && node->child_count == 1 &&
        (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0) &&
        node->children[0] && node->children[0]->type == AST_IDENTIFIER &&
        node->children[0]->value && strcmp(node->children[0]->value, name) == 0) {
        return 1;
    }
    /* `name.push(v)` writes `name` (#3568): the closure's copy of a slice
     * grew under the copy the environment holds, so a push is a write the
     * frames share through a cell, as an assignment is. */
    if (ast_pushes_name(node, name)) return 1;
    // Tuple destructure assigns to each non-discard target; if `name` is
    // any of them, treat as assignment for promotion analysis. Without
    // this, `out, status, _ = sh(...)` inside a closure body would
    // miscompile against an unpromoted outer-scope `out` (closure-shadow
    // -tuple-destructure bug, svn-aether porter Round 238/239).
    if (node->type == AST_TUPLE_DESTRUCTURE && node->child_count >= 2) {
        int var_count = node->child_count - 1;
        for (int j = 0; j < var_count; j++) {
            ASTNode* var = node->children[j];
            if (var && var->value && strcmp(var->value, name) == 0 &&
                strcmp(var->value, "_") != 0) {
                return 1;
            }
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        if (is_assigned_to(node->children[i], name)) return 1;
    }
    return 0;
}

/* The built-in functions. A name on this list is a capture only when the
 * enclosing scope binds it: see builtin_is_not_captured. */
static int is_builtin_name(const char* name) {
    static const char* builtins[] = {
        "print", "println", "make", "spawn", "exit", "sleep", "free",
        "getenv", "atoi", "clock_ns", "typeof", "is_type", "convert_type",
        "print_char", "wait_for_idle", "each", "map", "filter", "__slice_readonly", "append",
        "__slice_take", "__slice_lend", "__slice_drop", "__slice_set", "__slice_push",
        "__slice_copy", "__slice_set_shared", "__slice_hold",
        NULL
    };
    for (int i = 0; builtins[i]; i++) {
        if (strcmp(name, builtins[i]) == 0) return 1;
    }
    return 0;
}

/* #2820: the declared type of field `field` of the struct `sname`, or
 * NULL. */
static Type* struct_literal_field_type(CodeGenerator* gen, const char* sname, const char* field) {
    ASTNode* sdef = (gen && gen->program && sname)
                        ? find_struct_definition_by_name(gen->program, sname) : NULL;
    for (int i = 0; sdef && field && i < sdef->child_count; i++) {
        ASTNode* f = sdef->children[i];
        if (f && f->type == AST_STRUCT_FIELD && f->value && strcmp(f->value, field) == 0)
            return f->node_type;
    }
    return NULL;
}

/* #2805: is `name`, used by the closure `viewer` in scope `scope`, a
 * module-level `var`, with no parameter of the scope chain spelled the same
 * (enclosing_decl_line says 0 for one)? Every `name = ...` in a function
 * writes the global (#701), so the enclosing function's bindings of the
 * name are the global's, and the closure reads and writes the global
 * itself. Taken for a capture, the name became a cell, or an env copy,
 * that shadowed the global for the whole enclosing function: neither the
 * closure's stores nor the function's own reached it. */
static int closure_name_is_module_global(CodeGenerator* gen, const char* scope,
                                         const char* name, ASTNode* viewer) {
    if (!is_module_global_var(gen, name)) return 0;
    return enclosing_decl_line(gen->program, scope, name, viewer) != 0;
}

/* Does `name`, used by the closure `viewer` in scope `scope` (NULL when
 * unknown), mean the built-in function of that name? A parameter or local
 * the enclosing scope calls `sleep` or `map` hides the built-in, and the
 * closure captures it as any other: skipped by its spelling alone, it was
 * left undeclared in the closure's C body, or, where libc has a function of
 * the name, read as that function's address. A name the closure only calls
 * (`only_called`) is still the built-in when the local comes after the
 * closure, since a local's scope starts at its declaration. */
static int builtin_is_not_captured(CodeGenerator* gen, const char* scope, const char* name,
                                   ASTNode* viewer, int only_called) {
    if (!is_builtin_name(name)) return 0;
    if (!scope) return 1;
    return only_called && enclosing_decl_line(gen->program, scope, name, viewer) > viewer->line;
}

// Internal recursive worker that tracks the enclosing function name.
static void discover_closures_scoped(CodeGenerator* gen, ASTNode* node, const char* enclosing_func) {
    if (!node) return;
    // Entering a function body switches the enclosing function for descendants.
    if (node->type == AST_FUNCTION_DEFINITION || node->type == AST_BUILDER_FUNCTION) {
        /* A clause of a set is a scope of its own (#2644). */
        const char* new_enc = node->value ? fn_scope_name(gen->program, node) : enclosing_func;
        /* #2805: the function's module decides which globals its closures
         * reach (is_module_global_var): in a function merged from a module,
         * a name the program also declares as a `var` is the function's
         * own local, captured as any other. */
        const char* saved_origin = gen->current_origin_module;
        gen->current_origin_module = node->origin_module;
        for (int i = 0; i < node->child_count; i++) {
            discover_closures_scoped(gen, node->children[i], new_enc);
        }
        gen->current_origin_module = saved_origin;
        return;
    }
    if (node->type == AST_MAIN_FUNCTION) {
        for (int i = 0; i < node->child_count; i++) {
            discover_closures_scoped(gen, node->children[i], "main");
        }
        return;
    }
    // Actor message handlers are mini-functions for promotion purposes.
    // Give each receive arm a synthetic enclosing-function name so captures
    // inside closures in a handler are promoted in that arm's scope alone.
    // Arm locals don't escape; each arm starts fresh. The name shape
    // `__actor_<ActorName>__arm_<idx>` is emitted by actor codegen when it
    // publishes the promoted set at the handler's generate_statement site.
    if (is_receive_arm_scope(node)) {   /* V2 and V1 shapes (#2492) */
        char arm_name[256];
        // Use the pointer as a quasi-unique disambiguator since we don't
        // have an arm index accessible here. Actor codegen will use the
        // same scheme.
        snprintf(arm_name, sizeof(arm_name), "__recv_arm_%p", (void*)node);
        for (int i = 0; i < node->child_count; i++) {
            discover_closures_scoped(gen, node->children[i], arm_name);
        }
        return;
    }
    /* docs/quote.md: a quote's captures are cells of the scope it is
     * written in; quote_promote_captures promotes them once discovery is
     * done. Its body is the tree's, and the node has no children left. */
    if (node->type == AST_QUOTE) {
        QuoteInfo* q = quote_of(node);
        if (q) q->scope = enclosing_func ? aether_intern(enclosing_func) : NULL;
        return;
    }
    if (node->type == AST_CLOSURE) {
        // Skip trailing blocks — they are inlined at the call site, not hoisted
        if (node->value && strcmp(node->value, "trailing") == 0) {
            // Still recurse into children to find nested non-trailing closures
            for (int i = 0; i < node->child_count; i++) {
                discover_closures_scoped(gen, node->children[i], enclosing_func);
            }
            return;
        }
        int id = gen->closure_counter++;
        // Store ID in closure node's value field for later reference
        char id_str[32];
        snprintf(id_str, sizeof(id_str), "%d", id);
        if (node->value) free(node->value);
        node->value = strdup(id_str);

        // Find the body (last child, should be AST_BLOCK)
        ASTNode* body = NULL;
        for (int i = node->child_count - 1; i >= 0; i--) {
            if (node->children[i] && node->children[i]->type == AST_BLOCK) {
                body = node->children[i];
                break;
            }
        }

        // Collect all identifiers in the body
        char** all_ids = NULL;
        int id_count = 0, id_cap = 0;
        collect_identifiers(body, &all_ids, &id_count, &id_cap);
        /* A call's callee is the call node's own name, not an identifier
         * child: `step(v)` through a captured `step: fn(int) -> int` must
         * capture `step` too (#2130 — it was left out of the env and the
         * body called an undeclared `step`). Unlike an identifier, a
         * callee is a capture only when the enclosing scope is known to
         * declare it: most callees are top-level functions, and the
         * unknown-scope fallback below must not turn those into
         * captures. */
        int first_callee = id_count;
        collect_callee_names(body, &all_ids, &id_count, &id_cap);

        // Filter to captures. A name is a capture iff it:
        //   - is not a parameter of this closure,
        //   - is not a built-in function the enclosing scope leaves unhidden,
        //   - is not declared at top-level of the closure's own body
        //     (implicit local — `x = expr` inside the closure shadows any
        //     same-named outer binding),
        //   - refers to a binding in the enclosing scope.
        // When enclosing_func is unknown (top-level closures etc.), fall back
        // to the old body-local heuristic.
        char** captures = NULL;
        int cap_count = 0, cap_cap = 0;
        for (int i = 0; i < id_count; i++) {
            int is_cap = 0;
            if (!is_discard_name(all_ids[i]) &&
                !is_closure_param(node, all_ids[i]) &&
                !builtin_is_not_captured(gen, enclosing_func, all_ids[i], node, i >= first_callee) &&
                !is_local_var(body, all_ids[i])) {
                if (enclosing_func) {
                    is_cap = is_declared_in_function(gen->program, enclosing_func, all_ids[i]) &&
                             !closure_name_is_module_global(gen, enclosing_func, all_ids[i], node);
                } else {
                    is_cap = i < first_callee;
                }
            }
            if (is_cap) {
                if (cap_count >= cap_cap) {
                    cap_cap = cap_cap ? cap_cap * 2 : 8;
                    captures = aether_xrealloc(captures, cap_cap * sizeof(char*));
                }
                captures[cap_count++] = strdup(all_ids[i]);
            }
            free(all_ids[i]);
        }
        free(all_ids);

        // Second pass for write-only captures: names that appear as
        // AST_VARIABLE_DECLARATION targets but are NOT captured via
        // the read path. `msg = "world"` in a closure where outer scope
        // declares `msg` at the top level is a mutation of the outer
        // binding, not a fresh local.
        //
        // Use TOP-LEVEL-ONLY declaration lookup here: if `v` is declared
        // at function top-level, a closure's `v = ...` captures it. If
        // `v` is only declared inside a nested block of the enclosing
        // function (e.g. main's `if key == EQUAL { v = ref_get(num) }`),
        // the two `v`s share a name by coincidence and are
        // independently-scoped locals — the closure's `v` is a fresh
        // local. This matches JavaScript/Ruby closure semantics where
        // captures lift from the function's own scope, not arbitrary
        // inner blocks.
        //
        // The reverse case (name appears as both read and write) is
        // handled above via the read-path — is_local_var returns false
        // when init_reads_self, so the read-path's enclosing-scope
        // check makes it a capture.
        if (enclosing_func) {
            char** writes = NULL;
            int write_count = 0, write_cap = 0;
            collect_write_targets(body, &writes, &write_count, &write_cap);
            for (int i = 0; i < write_count; i++) {
                // Already captured via the read path?
                int already = 0;
                for (int k = 0; k < cap_count; k++) {
                    if (strcmp(captures[k], writes[i]) == 0) { already = 1; break; }
                }
                if (already) { free(writes[i]); continue; }
                // Skip the discard `_` and closure params. A built-in's name
                // needs no test of its own: a write is to a variable, and
                // the position check below finds whose.
                if (is_discard_name(writes[i]) || is_closure_param(node, writes[i])) {
                    free(writes[i]);
                    continue;
                }
                // A write `name = expr` in the closure captures an enclosing
                // binding only when that binding is VISIBLE from the closure
                // (the enclosing scope's own top level, or a trailing block the
                // closure sits inside) AND *precedes* it. A same-named binding
                // that comes after the closure, or lives in a sibling trailing
                // block or an if/for/while body, is an unrelated local
                // (#2189): the closure's `name = expr` is then its own fresh
                // local, so promoting it emitted C referencing a name declared
                // later or already out of scope (an undeclared use), or, for a
                // nested closure two levels in, a write-through into a cell
                // that closure's env owns and frees -> heap-use-after-free. A
                // binding that precedes the closure in its scope is genuinely
                // mutated through, and stays a capture.
                int decl_line = enclosing_decl_line(gen->program, enclosing_func,
                                                    writes[i], node);
                if (decl_line <= node->line &&
                    !closure_name_is_module_global(gen, enclosing_func, writes[i], node)) {
                    if (cap_count >= cap_cap) {
                        cap_cap = cap_cap ? cap_cap * 2 : 8;
                        captures = aether_xrealloc(captures, cap_cap * sizeof(char*));
                    }
                    captures[cap_count++] = strdup(writes[i]);
                }
                free(writes[i]);
            }
            free(writes);
        }

        // Register closure
        if (gen->closure_count >= gen->closure_capacity) {
            gen->closure_capacity = gen->closure_capacity ? gen->closure_capacity * 2 : 16;
            gen->closures = aether_xrealloc(gen->closures, gen->closure_capacity * sizeof(gen->closures[0]));
        }
        gen->closures[gen->closure_count].id = id;
        gen->closures[gen->closure_count].closure_node = node;
        gen->closures[gen->closure_count].captures = captures;
        gen->closures[gen->closure_count].capture_types = NULL; // resolved during emit
        gen->closures[gen->closure_count].capture_count = cap_count;
        gen->closures[gen->closure_count].parent_func = enclosing_func ? strdup(enclosing_func) : NULL;
        gen->closures[gen->closure_count].origin_module = gen->current_origin_module;
        gen->closure_count++;
    }

    // Recurse into children first. An AST_VARIABLE_DECLARATION whose RHS is
    // an AST_CLOSURE needs the closure to be discovered (and its value set to
    // the id string) before we can seed closure_var_map below.
    //
    // A hoisted closure is a scope boundary: everything below it captures from
    // the closure's own C frame, so descendants get its synthetic scope name.
    // (Note this runs AFTER the capture analysis above, which correctly used
    // the closure's own enclosing scope.) Trailing blocks are not a boundary —
    // they inline at the call site — and are handled by the early return above.
    char child_scope[64];
    const char* inner_scope = enclosing_func;
    if (is_hoisted_closure(node)) {
        closure_scope_name(node, child_scope, sizeof(child_scope));
        inner_scope = child_scope;
    }
    for (int i = 0; i < node->child_count; i++) {
        discover_closures_scoped(gen, node->children[i], inner_scope);
    }

    // Seed closure_var_map so call() emission inside other closure bodies
    // (which runs before the main statement walk) can resolve captured
    // closures back to their concrete id.
    if (node->type == AST_VARIABLE_DECLARATION && node->value && node->child_count > 0) {
        ASTNode* rhs = node->children[0];
        int cid_to_bind = -1;
        if (rhs && rhs->type == AST_CLOSURE && rhs->value) {
            cid_to_bind = atoi(rhs->value);
        } else if (rhs && rhs->type == AST_FUNCTION_CALL && rhs->value) {
            /* A call to a function every `return` of which gives the same
             * closure variable binds to that closure: `w = build_pair()`
             * where build_pair ends in `return wrapped`. One that returns
             * another closure on some path has no single one. */
            ASTNode* target_fn = find_function_definition_by_name(gen->program, rhs->value);
            for (int i = 0; target_fn && i < target_fn->child_count; i++) {
                ASTNode* body = target_fn->children[i];
                if (!body || body->type != AST_BLOCK) continue;
                cid_to_bind = returns_one_closure(gen, body,
                                                  fn_scope_name(gen->program, target_fn), -2);
                if (cid_to_bind == -2) cid_to_bind = -1;
                break;
            }
        }
        // A variable previously bound to a different closure (either via
        // declaration or via an earlier reassignment) has no single
        // identity: the bind marks it ambiguous so call() falls back to
        // generic function-pointer dispatch through .fn. A binding to a
        // closure value this walk cannot name (a struct field, a parameter,
        // a call whose result it does not know) is bound as -1 for the same
        // reason: left out, the variable kept the literal it was bound to
        // before (or after, in a loop), and call() ran that one.
        Type* vt = node->node_type ? node->node_type : (rhs ? rhs->node_type : NULL);
        int closure_typed = vt && vt->kind == TYPE_FUNCTION && !vt->is_fnptr;
        if (cid_to_bind >= 0 || closure_typed) {
            closure_var_bind(gen, enclosing_func, node->value, cid_to_bind);
        }
    }
    /* #2903: a slot of a tuple destructure binds its variable too, to the
     * closure at its position of the tuple, which this walk cannot name
     * (`f, n = pair(5)`). The slot has no initializer of its own, so the
     * declaration case above left it out, the variable kept the literal it
     * was bound to before, and call(f) ran that one. */
    if (node->type == AST_TUPLE_DESTRUCTURE && node->child_count >= 2) {
        ASTNode* rhs = node->children[node->child_count - 1];
        Type* tt = rhs ? rhs->node_type : NULL;
        for (int i = 0; i + 1 < node->child_count; i++) {
            ASTNode* slot = node->children[i];
            if (!slot || !slot->value || strcmp(slot->value, "_") == 0) continue;
            Type* st = slot->node_type;
            if ((!st || st->kind == TYPE_UNKNOWN) && tt && tt->kind == TYPE_TUPLE &&
                i < tt->tuple_count)
                st = tt->tuple_types[i];
            if (st && st->kind == TYPE_FUNCTION && !st->is_fnptr)
                closure_var_bind(gen, enclosing_func, slot->value, -1);
        }
    }
}

// Resolve call(<closure_var>) in `scope` to the concrete return type, or NULL.
static Type* resolve_call_type(CodeGenerator* gen, ASTNode* call_expr, const char* scope) {
    if (!call_expr || call_expr->type != AST_FUNCTION_CALL ||
        !call_expr->value || strcmp(call_expr->value, "call") != 0 ||
        call_expr->child_count < 1 || !call_expr->children[0] ||
        call_expr->children[0]->type != AST_IDENTIFIER ||
        !call_expr->children[0]->value) return NULL;
    int callee_id = closure_var_id(gen, scope, call_expr->children[0]->value);
    if (callee_id < 0) return NULL;
    for (int cj = 0; cj < gen->closure_count; cj++) {
        if (gen->closures[cj].id != callee_id) continue;
        ASTNode* cnode = gen->closures[cj].closure_node;
        ASTNode* cbody = NULL;
        for (int k = cnode->child_count - 1; k >= 0; k--) {
            if (cnode->children[k] && cnode->children[k]->type == AST_BLOCK) {
                cbody = cnode->children[k];
                break;
            }
        }
        /* #2501: a tuple result is the typechecker's (the first value
         * alone is not what the call yields). */
        ASTNode* first_ret = cbody ? find_first_value_return(cbody) : NULL;
        if (first_ret && first_ret->child_count > 1) return NULL;
        ASTNode* ret = cbody ? find_first_return_expr(cbody) : NULL;
        if (ret && ret->node_type && ret->node_type->kind != TYPE_UNKNOWN &&
            ret->node_type->kind != TYPE_INT) {
            // TYPE_INT is the typechecker default and may be wrong for
            // call-of-call chains — prefer anything else.
            return ret->node_type;
        }
        break;
    }
    return NULL;
}

// Walk the AST and patch AST_FUNCTION_CALL nodes of the form `call(x, ...)`
// where `x` resolves through closure_var_map to a known closure. Sets the
// call expression's node_type to match the closure's return type so that
// downstream consumers (print/println format selection, variable-decl C
// type selection, etc.) generate correct C. The global `call` symbol is
// typed TYPE_INT, which is wrong for any closure that returns a string or
// pointer.
static void propagate_call_return_types_in(CodeGenerator* gen, ASTNode* node,
                                           Type* fn_ret, const char* scope);

static void propagate_call_return_types(CodeGenerator* gen, ASTNode* node) {
    propagate_call_return_types_in(gen, node, NULL, NULL);
}

/* `fn_ret` is the declared return type of the function/closure whose body we
 * are inside, or NULL at the top level. It resolves the one case
 * resolve_call_type cannot: `call(f, ...)` where `f` is a `fn` PARAMETER, so
 * there is no closure body to read a type from. In `-> ptr f(...) { return
 * call(f, v) }` the context supplies it. Without this the global `call`
 * symbol's TYPE_INT default reaches codegen, which casts the closure to an
 * int-returning function pointer and truncates a returned pointer.
 *
 * `scope` names the scope the walk is in, as discover_closures_scoped
 * names it, which is where a `call(f)` resolves `f` (#2513). */
static void propagate_call_return_types_in(CodeGenerator* gen, ASTNode* node,
                                           Type* fn_ret, const char* scope) {
    if (!node) return;
    if (node->type == AST_FUNCTION_DEFINITION ||
        node->type == AST_BUILDER_FUNCTION) {
        Type* inner = node->node_type;
        for (int i = 0; i < node->child_count; i++) {
            propagate_call_return_types_in(gen, node->children[i], inner,
                                           node->value ? fn_scope_name(gen->program, node) : scope);
        }
        return;
    }
    if (node->type == AST_MAIN_FUNCTION || is_receive_arm_scope(node)) {
        char arm_name[64];
        snprintf(arm_name, sizeof(arm_name), "__recv_arm_%p", (void*)node);
        const char* inner = node->type == AST_MAIN_FUNCTION ? "main" : arm_name;
        for (int i = 0; i < node->child_count; i++) {
            propagate_call_return_types_in(gen, node->children[i], fn_ret, inner);
        }
        return;
    }
    /* A closure body is its OWN return context: its type comes from
     * resolve_closure_return_type, not from the enclosing function.
     * Carrying the outer type in would stamp `return call(...)` inside
     * a closure with the enclosing function's return type, which is how
     * `bump = || { return call(digit, 1) }` inside a closure-returning
     * builder got typed as the closure struct instead of int. A call's
     * trailing block runs inline: its returns are the function's, so it
     * keeps the function's type (#2766). */
    if (node->type == AST_CLOSURE) {
        char own[64];
        const char* inner = scope;
        if (is_hoisted_closure(node)) {
            closure_scope_name(node, own, sizeof(own));
            inner = own;
        }
        Type* ret = ast_is_own_function(node) ? NULL : fn_ret;
        for (int i = 0; i < node->child_count; i++) {
            propagate_call_return_types_in(gen, node->children[i], ret, inner);
        }
        return;
    }
    if (node->type == AST_RETURN_STATEMENT && node->child_count == 1 &&
        fn_ret && fn_ret->kind != TYPE_UNKNOWN && fn_ret->kind != TYPE_INT) {
        ASTNode* r = node->children[0];
        if (r && r->type == AST_FUNCTION_CALL && r->value &&
            strcmp(r->value, "call") == 0 &&
            (!r->node_type || r->node_type->kind == TYPE_INT ||
             r->node_type->kind == TYPE_UNKNOWN) &&
            !resolve_call_type(gen, r, scope)) {
            r->node_type = clone_type(fn_ret);
        }
    }
    Type* resolved = resolve_call_type(gen, node, scope);
    if (resolved && (!node->node_type || node->node_type->kind != resolved->kind)) {
        node->node_type = clone_type(resolved);
    }
    // Back-propagate into variable declarations whose initializer is a
    // call(<closure_var>) — otherwise the var is declared `int` based on
    // the typechecker's stale default and later casts or format-string
    // selection go wrong.
    if (node->type == AST_VARIABLE_DECLARATION && node->child_count > 0) {
        Type* init_resolved = resolve_call_type(gen, node->children[0], scope);
        if (init_resolved && (!node->node_type || node->node_type->kind == TYPE_INT)) {
            node->node_type = clone_type(init_resolved);
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        propagate_call_return_types_in(gen, node->children[i], fn_ret, scope);
    }
}

// Add `name` to a function's promoted-names entry in gen->promoted_funcs,
// creating the entry if absent, de-duplicating names within it.
static void add_promoted_name(CodeGenerator* gen, const char* func_name, const char* name) {
    if (!func_name || !name) return;
    int idx = -1;
    for (int i = 0; i < gen->promoted_func_count; i++) {
        if (strcmp(gen->promoted_funcs[i].func_name, func_name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (gen->promoted_func_count >= gen->promoted_func_capacity) {
            gen->promoted_func_capacity = gen->promoted_func_capacity ? gen->promoted_func_capacity * 2 : 8;
            gen->promoted_funcs = aether_xrealloc(gen->promoted_funcs,
                gen->promoted_func_capacity * sizeof(gen->promoted_funcs[0]));
        }
        idx = gen->promoted_func_count++;
        gen->promoted_funcs[idx].func_name = strdup(func_name);
        gen->promoted_funcs[idx].names = NULL;
        gen->promoted_funcs[idx].count = 0;
    }
    for (int i = 0; i < gen->promoted_funcs[idx].count; i++) {
        if (strcmp(gen->promoted_funcs[idx].names[i], name) == 0) return;
    }
    gen->promoted_funcs[idx].names = aether_xrealloc(gen->promoted_funcs[idx].names,
        (gen->promoted_funcs[idx].count + 1) * sizeof(char*));
    gen->promoted_funcs[idx].names[gen->promoted_funcs[idx].count++] = strdup(name);
}

// Route 1 promotion analysis. After discover_closures has run, we know every
// closure's captures and its parent function. Scan each closure's body for
// captures that are assigned to; those names must be heap-promoted in the
// parent function (so outer reads/writes, and sibling closures, all share
// the same cell).
//
// When the parent scope is itself a closure, the promotion has to be recorded
// at EVERY scope from the writer up to the one that actually declares the name.
// The declaring scope mints the heap cell; each closure in between holds a `T*`
// env slot and forwards the pointer. Stopping at the immediate parent would
// give the intermediate closure a `T*` slot fed from a plain `T` local — a
// pointer-from-integer miscompile.
static void promote_up_from(CodeGenerator* gen, const char* start_scope, const char* cap) {
    const char* scope = start_scope;
    for (;;) {
        add_promoted_name(gen, scope, cap);
        if (strncmp(scope, "__closure_", 10) != 0) return;  // reached a real function
        ASTNode* c = find_closure_by_name(gen->program, scope);
        if (!c) return;
        // The scope that declares the name owns the cell — stop there.
        if (is_closure_param(c, cap)) return;
        if (subtree_declares(last_block_child(c), cap)) return;
        // Otherwise the name is this closure's own capture: keep climbing.
        scope = find_enclosing_scope_name(gen->program, c);
        if (!scope) return;
    }
}

static Type* lookup_var_type(CodeGenerator* gen, const char* var_name, const char* parent_func);

/* A capture holding a struct or a fixed-size array by value (not through a
 * pointer, a slice or a reference): a field or element write in a closure
 * changes the variable itself, so it needs the shared cell as a bare
 * `name = ...` does (#2458; arrays #2474). */
static int capture_is_held_by_value(CodeGenerator* gen, const char* name,
                                    const char* parent_func) {
    Type* t = lookup_var_type(gen, name, parent_func);
    return t && (t->kind == TYPE_STRUCT ||
                 (type_is_sized_array(t) && t->array_size > 0));
}

static void compute_promoted_captures(CodeGenerator* gen) {
    for (int ci = 0; ci < gen->closure_count; ci++) {
        const char* parent_func = gen->closures[ci].parent_func;
        if (!parent_func) continue;
        ASTNode* body = last_block_child(gen->closures[ci].closure_node);
        if (!body) continue;
        for (int j = 0; j < gen->closures[ci].capture_count; j++) {
            const char* cap = gen->closures[ci].captures[j];
            if (!cap) continue;
            if (is_assigned_to(body, cap) ||
                (is_written_through(body, cap) &&
                 capture_is_held_by_value(gen, cap, parent_func))) {
                promote_up_from(gen, parent_func, cap);
            }
        }
    }
}

static int capture_is_promoted(CodeGenerator* gen, const char* name, const char* parent_func);

/* The closure whose scope is `scope` (its entry's index), when it captures
 * `name`; -1 otherwise. */
static int closure_capturing(CodeGenerator* gen, const char* scope, const char* name) {
    if (!scope || !name || strncmp(scope, "__closure_", 10) != 0) return -1;
    for (int ci = 0; ci < gen->closure_count; ci++) {
        char nm[64];
        closure_scope_name(gen->closures[ci].closure_node, nm, sizeof(nm));
        if (strcmp(nm, scope) != 0) continue;
        for (int k = 0; k < gen->closures[ci].capture_count; k++) {
            if (gen->closures[ci].captures[k] && strcmp(gen->closures[ci].captures[k], name) == 0)
                return ci;
        }
        return -1;
    }
    return -1;
}

/* A closure made inside another one captures from that closure's C frame,
 * where a promoted capture is the cell's pointer. promote_up_from records a
 * name from the closure that writes it outwards; one that only reads it,
 * inside a closure that captured it, was told of no cell and copied the
 * pointer into a slot of the variable's own type. So a name promoted where a
 * closure is made is promoted in that closure's scope too, whenever it
 * captures it, carried inwards until nothing changes. */
static void promote_into_nested(CodeGenerator* gen) {
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int ci = 0; ci < gen->closure_count; ci++) {
            const char* scope = gen->closures[ci].parent_func;
            for (int j = 0; j < gen->closures[ci].capture_count; j++) {
                const char* cap = gen->closures[ci].captures[j];
                int oi = closure_capturing(gen, scope, cap);
                if (oi < 0 || capture_is_promoted(gen, cap, scope) ||
                    !capture_is_promoted(gen, cap, gen->closures[oi].parent_func)) continue;
                add_promoted_name(gen, scope, cap);
                changed = 1;
            }
        }
    }
}

// Lookup: are the promoted names for `func_name` non-empty? Returns the list
// and count via out params; both may be NULL/0 when the function has none.
void get_promoted_names_for_func(CodeGenerator* gen, const char* func_name,
                                 char*** out_names, int* out_count) {
    *out_names = NULL;
    *out_count = 0;
    if (!func_name) return;
    for (int i = 0; i < gen->promoted_func_count; i++) {
        if (strcmp(gen->promoted_funcs[i].func_name, func_name) == 0) {
            *out_names = gen->promoted_funcs[i].names;
            *out_count = gen->promoted_funcs[i].count;
            return;
        }
    }
}

// Convenience: is `name` promoted in the current codegen context?
int is_promoted_capture(CodeGenerator* gen, const char* name) {
    if (!name) return 0;
    for (int i = 0; i < gen->current_promoted_capture_count; i++) {
        if (gen->current_promoted_captures[i] &&
            strcmp(gen->current_promoted_captures[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Add `name` to closure ci's capture list if not already present.
static void add_capture(CodeGenerator* gen, int ci, const char* name) {
    if (is_discard_name(name)) return;
    for (int i = 0; i < gen->closures[ci].capture_count; i++) {
        if (strcmp(gen->closures[ci].captures[i], name) == 0) return;
    }
    int n = gen->closures[ci].capture_count;
    gen->closures[ci].captures = aether_xrealloc(gen->closures[ci].captures,
                                         (n + 1) * sizeof(char*));
    gen->closures[ci].captures[n] = strdup(name);
    gen->closures[ci].capture_count = n + 1;
}

// Transitive capture: a closure must also capture everything its NESTED
// closures capture from scopes further out.
//
// The inner closure's construction site is emitted inside the outer closure's C
// function and reads each captured name raw (`_ae_ce->nm = nm;`), so every name the
// inner env needs must be live in the outer frame — as the outer's own local,
// its param, or its own capture (the `T nm = _ae_env->nm;` prologue alias). The
// per-closure analysis can't see this: it stops at nested closures, by design,
// because their locals are a different scope.
//
// So propagate outward to a fixpoint: for each closure whose parent scope is
// another closure, any capture that is not local to that parent closure must be
// captured by the parent too. Iterating to a fixpoint (rather than one pass)
// carries a name up through an arbitrarily deep nest, one level per round.
static void propagate_nested_captures(CodeGenerator* gen) {
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int ci = 0; ci < gen->closure_count; ci++) {
            const char* parent = gen->closures[ci].parent_func;
            if (!parent || strncmp(parent, "__closure_", 10) != 0) continue;
            // Find the enclosing closure's own entry.
            int pi = -1;
            for (int k = 0; k < gen->closure_count; k++) {
                char nm[64];
                closure_scope_name(gen->closures[k].closure_node, nm, sizeof(nm));
                if (strcmp(nm, parent) == 0) { pi = k; break; }
            }
            if (pi < 0) continue;
            ASTNode* pnode = gen->closures[pi].closure_node;
            ASTNode* pbody = last_block_child(pnode);
            for (int j = 0; j < gen->closures[ci].capture_count; j++) {
                const char* cap = gen->closures[ci].captures[j];
                // Already live in the parent closure's own frame — as a param
                // or a local it declares anywhere in its body. The chain ends.
                if (is_closure_param(pnode, cap)) continue;
                if (subtree_declares(pbody, cap)) continue;
                int before = gen->closures[pi].capture_count;
                add_capture(gen, pi, cap);
                if (gen->closures[pi].capture_count != before) changed = 1;
            }
        }
    }
}

/* docs/quote.md: every variable a quote captures lives in a shared cell for
 * as long as the tree does, so the tree reads the variable itself, not a
 * copy, and sees the program change it. A closure promotes a capture only
 * when it writes it; a quote promotes every one. A quote inside a hoisted
 * closure needs the variable in that closure's env too, which the nested-
 * capture pass then carries further out. */
static void quote_add_closure_captures(CodeGenerator* gen) {
    for (int qi = 0; qi < quote_count(); qi++) {
        QuoteInfo* q = quote_at(qi);
        if (!q || !q->scope || strncmp(q->scope, "__closure_", 10) != 0) continue;
        for (int ci = 0; ci < gen->closure_count; ci++) {
            char nm[64];
            closure_scope_name(gen->closures[ci].closure_node, nm, sizeof(nm));
            if (strcmp(nm, q->scope) != 0) continue;
            ASTNode* cnode = gen->closures[ci].closure_node;
            for (int k = 0; k < q->ncaps; k++) {
                const char* cap = q->caps[k].name;
                if (q->caps[k].global) continue;
                if (is_closure_param(cnode, cap)) continue;
                if (subtree_declares(last_block_child(cnode), cap)) continue;
                add_capture(gen, ci, cap);
            }
        }
    }
}

static void quote_promote_captures(CodeGenerator* gen) {
    for (int qi = 0; qi < quote_count(); qi++) {
        QuoteInfo* q = quote_at(qi);
        if (!q || !q->scope) continue;
        for (int k = 0; k < q->ncaps; k++) {
            if (q->caps[k].global) continue;   /* a global is its own cell */
            promote_up_from(gen, q->scope, q->caps[k].name);
        }
    }
}

// Public entry point — starts at program root with no enclosing function.
void discover_closures(CodeGenerator* gen, ASTNode* node) {
    scope_index_build(gen->program);
    discover_closures_scoped(gen, node, NULL);
    // Second pass: now that closure_var_map is fully populated, propagate
    // return types back onto call() expressions the typechecker left as int.
    propagate_call_return_types(gen, node);
    quote_add_closure_captures(gen);
    // Third pass: carry captures of nested closures out to their enclosing
    // closure, whose C frame the inner env is built from.
    propagate_nested_captures(gen);
    quote_promote_captures(gen);
    // Fourth pass: compute which captures need heap promotion per function.
    compute_promoted_captures(gen);
    promote_into_nested(gen);
}

// Find the enclosing AST_ACTOR_DEFINITION that contains `arm_node`.
// Returns NULL if arm_node isn't inside any actor.
static ASTNode* find_enclosing_actor(ASTNode* root, ASTNode* arm_node) {
    if (!root || !arm_node) return NULL;
    if (root->type == AST_ACTOR_DEFINITION) {
        // Check if arm_node is a descendant of this actor.
        for (int i = 0; i < root->child_count; i++) {
            ASTNode* child = root->children[i];
            if (!child) continue;
            if (child == arm_node) return root;
            // Dive one level deeper — the receive block sits under actor,
            // arms sit under the receive block.
            for (int j = 0; j < child->child_count; j++) {
                if (child->children[j] == arm_node) return root;
            }
        }
    }
    for (int i = 0; i < root->child_count; i++) {
        ASTNode* found = find_enclosing_actor(root->children[i], arm_node);
        if (found) return found;
    }
    return NULL;
}

/* #2890: why a closure made in a receive arm cannot read the state field
 * `sd` declares, or NULL when it can. The closure copies the field when it
 * is made (capture_source), and the copy must hold everything it reads,
 * since the next store into the state releases what the field held:
 *   - a scalar, an enum or a bitset is its value;
 *   - a `ptr` or an actor reference is a handle no slot owns, copied as a
 *     local's is;
 *   - a string is retained (aether_str_capture), a closure too (#2494);
 *   - a struct is copied, by `_aether_copy_<Name>` when it owns strings, closures
 *     or arrays (#2504), so the copy holds its own;
 *   - a tuple, an optional, a sum and a fixed-size array are copied with a
 *     reference taken to each part they own (capture_take, #2921, #3005);
 *   - a slice's buffer is counted (#3568): the copy takes a reference of
 *     its own to it (capture_take), which the environment gives back.
 * A fixed-size array of slices is not judged here and is refused. */
static const char* arm_closure_state_read_refusal(CodeGenerator* gen, ASTNode* closure,
                                                  ASTNode* sd) {
    Type* t = sd ? sd->node_type : NULL;
    if (!t) return "its type is not known here";
    switch (t->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32:
        case TYPE_UINT16: case TYPE_UINT8: case TYPE_DURATION: case TYPE_FLOAT:
        case TYPE_LONGDOUBLE: case TYPE_FLOAT32: case TYPE_BOOL: case TYPE_BYTE:
        case TYPE_ENUM: case TYPE_BITSET: case TYPE_BITSTRUCT:
        case TYPE_PTR: case TYPE_ACTOR_REF: case TYPE_STRING: case TYPE_FUNCTION:
        case TYPE_STRUCT: case TYPE_TUPLE: case TYPE_OPTIONAL: case TYPE_SUM:
            return NULL;
        case TYPE_ARRAY: {
            Type* e = t->element_type;
            if (!e) return "its element type is not known here";
            if (t->array_size <= 0) return NULL;   /* a slice, counted (#3568) */
            switch (e->kind) {
                case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32:
                case TYPE_UINT16: case TYPE_UINT8: case TYPE_DURATION: case TYPE_FLOAT:
                case TYPE_LONGDOUBLE: case TYPE_FLOAT32: case TYPE_BOOL: case TYPE_BYTE:
                case TYPE_ENUM: case TYPE_BITSET: case TYPE_BITSTRUCT:
                case TYPE_PTR: case TYPE_ACTOR_REF:
                    return NULL;
                case TYPE_STRING: case TYPE_FUNCTION: case TYPE_STRUCT:
                case TYPE_TUPLE: case TYPE_OPTIONAL: case TYPE_SUM:
                    /* The copy takes a reference to each element (#2921). */
                    return NULL;
                default:
                    return "an array of these is not judged here";
            }
        }
        default:
            return "a value of this kind is not judged here";
    }
}

// L4 validation: a closure inside an actor handler that writes to an
// actor state field is currently miscompiled (the closure has no access
// to `self`, so `state_field = ...` emits a stale-local write). Until
// threading self through the closure env is implemented, reject the
// pattern at compile time with a clear error. Returns 0 on failure
// (errors were reported via aether_error_report), 1 otherwise.
// #2890: a closure that reads a state field it cannot copy safely
// (arm_closure_state_read_refusal) is refused the same way.
int validate_closure_state_mutations(CodeGenerator* gen, ASTNode* program) {
    int ok = 1;
    for (int ci = 0; ci < gen->closure_count; ci++) {
        const char* parent_func = gen->closures[ci].parent_func;
        if (!parent_func || strncmp(parent_func, "__recv_arm_", 11) != 0) continue;

        // Find the arm node, then its enclosing actor.
        ASTNode* arm = find_receive_arm_by_name(program, parent_func);
        if (!arm) continue;
        ASTNode* actor = find_enclosing_actor(program, arm);
        if (!actor) continue;

        // Collect state field names: AST_STATE_DECLARATION or
        // AST_VARIABLE_DECLARATION children of the actor with
        // annotation marking them as state vars. Actors typically list
        // state decls as top-level children of AST_ACTOR_DEFINITION.
        // Every one (#3574): 64 slots left a write to a state field past
        // the 64th unrefused, and the closure wrote a stale local.
        ASTNode* closure = gen->closures[ci].closure_node;
        ASTNode* body = NULL;
        for (int k = closure->child_count - 1; k >= 0; k--) {
            if (closure->children[k] && closure->children[k]->type == AST_BLOCK) {
                body = closure->children[k];
                break;
            }
        }
        if (!body) continue;
        size_t slots = (size_t)(actor->child_count > 0 ? actor->child_count : 1);
        const char** state_names = (const char**)aether_xrealloc(NULL, sizeof(char*) * slots);
        ASTNode** state_decls = (ASTNode**)aether_xrealloc(NULL, sizeof(ASTNode*) * slots);
        int state_count = 0;
        for (int j = 0; j < actor->child_count; j++) {
            ASTNode* c = actor->children[j];
            if (!c || !c->value) continue;
            if (c->type == AST_STATE_DECLARATION ||
                (c->type == AST_VARIABLE_DECLARATION && c->annotation &&
                 strcmp(c->annotation, "state") == 0)) {
                state_decls[state_count] = c;
                state_names[state_count++] = c->value;
            }
        }
        if (state_count == 0) {
            free(state_names);
            free(state_decls);
            continue;
        }

        // Walk the closure body looking for assignments to any of the
        // state field names.
        for (int n = 0; n < state_count; n++) {
            /* An element or field write (`hist[i] = v`, `pos.x += 1`)
             * writes the state field as much as `hist = ...` does. A state
             * array is no capture the closure could share in a cell (#2474):
             * it lives in the actor, which the closure cannot reach. */
            if (!is_assigned_to(body, state_names[n]) &&
                !is_written_through(body, state_names[n])) {
                /* #2890: a field the closure only reads is copied into it;
                 * a copy that would not hold what it reads is refused. */
                int captured = 0;
                for (int k = 0; k < gen->closures[ci].capture_count && !captured; k++)
                    captured = gen->closures[ci].captures[k] &&
                               strcmp(gen->closures[ci].captures[k], state_names[n]) == 0;
                const char* why = captured
                    ? arm_closure_state_read_refusal(gen, closure, state_decls[n]) : NULL;
                if (!why) continue;
                const char* rmsg = "";
                rmsg = aether_internf(
                    "closure inside actor '%s' handler reads state field '%s' (%s): "
                    "not supported, the closure copies the field when it is made and %s, "
                    "so a later store into the state would free what it reads",
                    actor->value ? actor->value : "actor", state_names[n],
                    state_decls[n]->node_type ? type_to_string(state_decls[n]->node_type)
                                              : "unknown",
                    why);
                const char* rsug = "";
                rsug = aether_internf(
                    "read what the closure needs out of '%s' into arm locals first "
                    "(an element `f = %s[0]`, a field `name = %s[0].name`) and use those",
                    state_names[n], state_names[n], state_names[n]);
                aether_error_full(rmsg, closure->line, closure->column, rsug,
                                  "in actor handler", AETHER_ERR_ACTOR_ERROR);
                ok = 0;
                continue;
            }
            // Report error. Location: closure node.
            const char* msg = "";
            const char* actor_name = actor->value ? actor->value : "actor";
            msg = aether_internf(
                "closure inside actor '%s' handler writes state field '%s': "
                "not supported (closures can't mutate actor state; the "
                "closure has no access to self)",
                actor_name, state_names[n]);
            const char* suggestion = aether_internf(
                "copy '%s' into an arm-local, mutate the local, then write "
                "back. See tests/syntax/README_closure_actor_state_limitation.md "
                "for the workaround pattern.",
                state_names[n]);
            aether_error_full(msg, closure->line, closure->column,
                              suggestion, "in actor handler",
                              AETHER_ERR_ACTOR_ERROR);
            ok = 0;
        }
        free(state_names);
        free(state_decls);
    }
    return ok;
}

// Find the type of a declaration of `var_name` anywhere in `node`'s subtree,
// including inside nested if/for/while blocks, but not inside a hoisted
// closure (whose locals are a different scope). Returns NULL if not found.
//
// The recursion into nested blocks is load-bearing and must stay in lockstep
// with `subtree_declares`, which is what decides a name IS a capture: a name
// declared inside a loop body (`while … { nm = string.concat(…) }`) is captured
// by a closure in that loop, so its type has to be resolvable from the same
// scope. A top-level-statements-only scan fell through to the "int" default and
// silently captured a string as an int — a -Wint-conversion warning and a
// segfault at run time, not a compile error.
static Type* decl_type_in_scope(ASTNode* node, const char* var_name) {
    if (!node) return NULL;
    if (is_hoisted_closure(node)) return NULL;
    if ((node->type == AST_VARIABLE_DECLARATION || node->type == AST_CONST_DECLARATION) &&
        node->value && strcmp(node->value, var_name) == 0) {
        if (node->node_type && node->node_type->kind != TYPE_UNKNOWN) {
            return node->node_type;
        }
        if (node->child_count > 0 && node->children[0] &&
            node->children[0]->node_type &&
            node->children[0]->node_type->kind != TYPE_UNKNOWN) {
            return node->children[0]->node_type;
        }
        // Declaration found but untyped — keep looking; a later re-declaration
        // or assignment of the same name may carry the resolved type.
    }
    /* #2769: a `catch` binding is the panic's reason, a string; a `some(v)`
     * binding is the matched optional's value. */
    if (node->type == AST_CATCH_CLAUSE && binds_scoped_name(node, var_name)) {
        static Type catch_reason_type = { .kind = TYPE_STRING };
        return &catch_reason_type;
    }
    if (node->type == AST_MATCH_STATEMENT && node->child_count > 0 && node->children[0] &&
        node->children[0]->node_type && node->children[0]->node_type->kind == TYPE_OPTIONAL &&
        node->children[0]->node_type->element_type) {
        for (int i = 1; i < node->child_count; i++) {
            ASTNode* arm = node->children[i];
            if (arm && arm->type == AST_MATCH_ARM && arm->child_count > 0 &&
                binds_scoped_name(arm->children[0], var_name))
                return node->children[0]->node_type->element_type;
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        Type* t = decl_type_in_scope(node->children[i], var_name);
        if (t) return t;
    }
    return NULL;
}

// Search a single function node for `var_name` as either a parameter
// (AST_PATTERN_VARIABLE directly under the function) or a local variable
// declaration inside the function body. Returns its type or NULL.
static Type* lookup_in_function(ASTNode* func, const char* var_name) {
    if (!func) return NULL;
    int is_main = (func->type == AST_MAIN_FUNCTION);
    // Parameters: for regular functions, direct children that are
    // AST_PATTERN_VARIABLE with matching value. main has no params.
    if (!is_main) {
        for (int i = 0; i < func->child_count; i++) {
            ASTNode* p = func->children[i];
            if (p && p->type == AST_PATTERN_VARIABLE && p->value &&
                strcmp(p->value, var_name) == 0 &&
                p->node_type && p->node_type->kind != TYPE_UNKNOWN) {
                return p->node_type;
            }
        }
    }
    // Locals: walk the body block(s), nested blocks included.
    for (int j = 0; j < func->child_count; j++) {
        ASTNode* body = func->children[j];
        if (!body || body->type != AST_BLOCK) continue;
        Type* t = decl_type_in_scope(body, var_name);
        if (t) return t;
    }
    return NULL;
}

// Look up a variable's type (NULL when unknown). If `parent_func` is non-NULL, prefer the
// parameters and locals of that function — this is the closure's lexical
// parent and the only correct place to resolve its captures. Fall back to a
// program-wide search for backward compatibility with call sites that don't
// yet pass a parent.
static Type* lookup_var_type(CodeGenerator* gen, const char* var_name, const char* parent_func) {
    if (!gen->program || !var_name) return NULL;
    // The parent scope may be another closure (`__closure_<ptr>`) — resolve
    // against its params/body, then chain up to ITS parent for names it in
    // turn captures. Falls through to the program-wide search below only if
    // the whole chain comes up empty.
    if (parent_func && strncmp(parent_func, "__closure_", 10) == 0) {
        ASTNode* c = find_closure_by_name(gen->program, parent_func);
        if (c) {
            for (int i = 0; i < c->child_count; i++) {
                ASTNode* p = c->children[i];
                if (p && p->type == AST_CLOSURE_PARAM && p->value &&
                    strcmp(p->value, var_name) == 0 &&
                    p->node_type && p->node_type->kind != TYPE_UNKNOWN) {
                    return p->node_type;
                }
            }
            /* A name the closure captures is the outer variable: a store in
             * its body is no declaration of another, and may give a value of
             * another type (a string into a `ptr`). */
            int ci = closure_capturing(gen, parent_func, var_name);
            if (ci >= 0) {
                Type* ot = lookup_var_type(gen, var_name, gen->closures[ci].parent_func);
                if (ot) return ot;
            }
            Type* t = decl_type_in_scope(last_block_child(c), var_name);
            if (t) return t;
            const char* outer = find_enclosing_scope_name(gen->program, c);
            if (outer) return lookup_var_type(gen, var_name, outer);
        }
        return NULL;
    }
    /* #2492: a receive arm binds its message pattern's names, typed by the
     * message's fields, and its body's locals. It resolves them itself: a
     * handler is no function, so the search below looked through every
     * function for the name and fell back to int. */
    if (parent_func && strncmp(parent_func, "__recv_arm_", 11) == 0) {
        ASTNode* arm = find_receive_arm_by_name(gen->program, parent_func);
        if (!arm) return NULL;
        ASTNode* pf = receive_arm_binding(arm, var_name);
        if (pf) {
            ASTNode* pattern = receive_arm_pattern(arm);
            return message_field_type(gen->program, pattern->value, pf->value);
        }
        /* #2890: a state field has its declared type; a store into it in
         * the arm is no local of another one. */
        ASTNode* sd = receive_arm_state_decl(gen->program, arm, var_name);
        if (sd && sd->node_type && sd->node_type->kind != TYPE_UNKNOWN) return sd->node_type;
        return decl_type_in_scope(receive_arm_body(arm), var_name);
    }
    // Parent-function-first lookup, through the program index (#2007).
    // A clause of a set is its own scope (#2644): two clauses may bind
    // one name to values of different types.
    if (parent_func) {
        ASTNode* top = find_clause_by_scope_name(gen->program, parent_func);
        if (!top && strcmp(parent_func, "main") == 0) {
            ProgramIndex* ix = program_index(gen->program);
            top = ix ? ix->main_fn : NULL;
        } else if (!top) {
            top = find_function_definition_by_name(gen->program, parent_func);
        }
        if (top) {
            Type* t = lookup_in_function(top, var_name);
            if (t) return t;
            // don't scan other functions — captured names resolve lexically
        }
    }
    // Fallback: program-wide search (kept for safety when parent_func is NULL
    // or when the var was declared at an unexpected location).
    for (int i = 0; i < gen->program->child_count; i++) {
        ASTNode* top = gen->program->children[i];
        if (!top) continue;
        if (top->type == AST_FUNCTION_DEFINITION || top->type == AST_BUILDER_FUNCTION || top->type == AST_MAIN_FUNCTION) {
            Type* t = lookup_in_function(top, var_name);
            if (t) return t;
        }
    }
    return NULL;
}

// The C type of a variable, through lookup_var_type; "int" when it has none.
const char* lookup_var_c_type(CodeGenerator* gen, const char* var_name, const char* parent_func) {
    Type* t = lookup_var_type(gen, var_name, parent_func);
    return t ? get_c_type(t) : "int"; // fallback
}

/* #2797: the type the cell of promoted variable `name` was made with, seen
 * from the scope being emitted: a closure that captures the name reaches
 * its parent's cell, typed as the closure's prologue types it
 * (lookup_var_type in the parent scope), and the scope that declares the
 * name types it by its own first binding. A store into the cell must take
 * the cell's type: the value's may be another one C converts to it (a
 * string into a `ptr`), and its own binding in a closure's body says the
 * value's. NULL when unknown. */
Type* promoted_cell_type(CodeGenerator* gen, const char* name) {
    const char* scope = gen ? gen->closure_var_scope : NULL;
    if (!scope || !name) return NULL;
    for (int depth = 0; scope && depth < 64 && strncmp(scope, "__closure_", 10) == 0; depth++) {
        int ci = 0, captured = 0;
        char nm[64];
        for (; ci < gen->closure_count; ci++) {
            closure_scope_name(gen->closures[ci].closure_node, nm, sizeof(nm));
            if (strcmp(nm, scope) == 0) break;
        }
        if (ci == gen->closure_count) return NULL;
        for (int k = 0; k < gen->closures[ci].capture_count && !captured; k++) {
            captured = gen->closures[ci].captures[k] &&
                       strcmp(gen->closures[ci].captures[k], name) == 0;
        }
        if (!captured) break;
        scope = gen->closures[ci].parent_func;
    }
    return scope ? lookup_var_type(gen, name, scope) : NULL;
}

/* #2464: a captured fixed-size array (`int[3] arr`), or NULL. Its C type
 * spells as `int[3]`, which is not a declarator: the env field, the
 * constructor parameter and the body alias each spell `int arr[3]` / the
 * element type instead, as a struct field does (generate_extern_struct_field),
 * and the capture copies it with memcpy, since a C array does not assign. */
static Type* capture_sized_array_type(CodeGenerator* gen, const char* name,
                                      const char* parent_func) {
    Type* t = lookup_var_type(gen, name, parent_func);
    return (t && type_is_sized_array(t) && t->array_size > 0) ? t : NULL;
}

/* #2464: a closure's copy of the array `name` it captures, element by
 * element. An array a `try` body writes is volatile (#2618), which memcpy's
 * plain source pointer would not accept (#2691); each element is read as
 * the array's type says it must be. `src` spells the array where the
 * closure is made (capture_source). */
static void emit_capture_array_copy(CodeGenerator* gen, const char* name, const char* src,
                                    Type* t) {
    fprintf(gen->output, "for (int _ae_k = 0; _ae_k < %d; _ae_k++) _ae_ce->%s[_ae_k] = %s[_ae_k];",
            t->array_size, name, src);
}

/* #2890: the capture `name` as the code that makes the closure reads it: a
 * state field of the actor whose handler makes it is `self->name` there,
 * as the arm's own reads spell it; anything else is its name. */
static const char* capture_source(CodeGenerator* gen, const char* name) {
    if (!is_actor_state_var(gen, name)) return name;
    const char* self = gen->state_self_alias ? gen->state_self_alias : "self";
    if (actor_state_atomic_bits(gen, name))   /* #3772: a relaxed read */
        return cg_internf("AETHER_STATE_LOAD(%s->%s)", self, name);
    return cg_internf("%s->%s", self, name);
}

static int capture_is_promoted(CodeGenerator* gen, const char* name, const char* parent_func);

/* #2921: a capture of an owning tuple, optional, sum, string sequence or
 * fixed-size array (not a shared cell): its type, or NULL. The environment's copy takes a reference
 * to each part (capture_take) and drops them with itself. */
static Type* capture_composite_type(CodeGenerator* gen, const char* name, const char* parent_func) {
    if (capture_is_promoted(gen, name, parent_func)) return NULL;
    Type* t = lookup_var_type(gen, name, parent_func);
    /* #3568: a slice the closure reads is held by its environment, with a
     * reference of its own, which the environment's teardown gives back. */
    if (t && type_is_slice(t)) return t;
    if (!t || !own_type_owns(gen, t)) return NULL;
    if (own_value_composite(gen, t) || t->kind == TYPE_PTR) return t;
    return type_is_sized_array(t) && t->array_size > 0 ? t : NULL;
}

/* What the environment's copy of `name`, of type `t`, holds published: the
 * closure may run on another thread, so the counts of what it reaches are
 * taken atomically from here on, a slice's, a string's, those a struct or
 * a tuple holds (own_publish_call). */
static void capture_publish(CodeGenerator* gen, const char* name, Type* t) {
    const char* pub = t ? own_publish_call(gen, t, cg_internf("_ae_ce->%s", name)) : NULL;
    if (pub) fprintf(gen->output, " %s;", pub);
}

/* The retain of the environment's copy of `name`, of composite type `t`,
 * and what it holds published. */
static void capture_take(CodeGenerator* gen, const char* name, Type* t) {
    if (type_is_slice(t))
        fprintf(gen->output, " aether_slice_retain(_ae_ce->%s);", name);
    else if (t->kind == TYPE_PTR)
        fprintf(gen->output, " _ae_ce->%s = string_seq_retain(_ae_ce->%s);", name, name);
    else if (t->kind == TYPE_ARRAY)
        fprintf(gen->output, " %s((%s*)_ae_ce->%s);", own_fn(gen, t, "retain"),
                get_c_type(t->element_type), name);
    else
        fprintf(gen->output, " %s(&_ae_ce->%s);", own_fn(gen, t, "retain"), name);
    capture_publish(gen, name, t);
}

// Resolve a closure's C return type from its body. Extracted so the
// pre-pass (forward declarations) and main pass (bodies) agree on the
// same signature. A closure with no return-value statements is void.
// A closure whose return expression is `call(<captured_closure>)` gets
// resolved through the captured closure's own body — the typechecker
// leaves those as TYPE_INT by default which is almost always wrong for
// call-of-call chains.
static const char* resolve_closure_return_type(CodeGenerator* gen, int ci) {
    ASTNode* closure = gen->closures[ci].closure_node;
    const char* parent_func = gen->closures[ci].parent_func;
    ASTNode* body_check = NULL;
    for (int i = closure->child_count - 1; i >= 0; i--) {
        if (closure->children[i] && closure->children[i]->type == AST_BLOCK) {
            body_check = closure->children[i];
            break;
        }
    }
    int has_return = body_check ? has_return_value(body_check) : 0;
    if (!has_return) return "void";
    /* #2501: `return a, b` makes the closure return a tuple. */
    Type* tuple = closure_tuple_return_type(closure);
    if (tuple) {
        const char* nm = closure_tuple_c_name(tuple);
        free_type(tuple);
        return nm;
    }
    const char* ret_type = "int";
    ASTNode* ret_expr = find_first_return_expr(body_check);
    int resolved = 0;
    if (ret_expr && ret_expr->type == AST_FUNCTION_CALL && ret_expr->value &&
        strcmp(ret_expr->value, "call") == 0 &&
        ret_expr->child_count >= 1 &&
        ret_expr->children[0] &&
        ret_expr->children[0]->type == AST_IDENTIFIER &&
        ret_expr->children[0]->value) {
        char own_scope[64];
        closure_scope_name(closure, own_scope, sizeof(own_scope));
        /* #2513: the callee as this closure's body sees the name. */
        int callee_id = closure_var_id(gen, own_scope, ret_expr->children[0]->value);
        for (int cj = 0; callee_id >= 0 && cj < gen->closure_count; cj++) {
            if (gen->closures[cj].id != callee_id) continue;
            ASTNode* callee_node = gen->closures[cj].closure_node;
            ASTNode* callee_body = NULL;
            for (int k = callee_node->child_count - 1; k >= 0; k--) {
                if (callee_node->children[k] &&
                    callee_node->children[k]->type == AST_BLOCK) {
                    callee_body = callee_node->children[k];
                    break;
                }
            }
            ASTNode* callee_ret = callee_body ? find_first_return_expr(callee_body) : NULL;
            Type* callee_tuple = closure_tuple_return_type(callee_node);   /* #2501 */
            if (callee_tuple) {
                ret_type = closure_tuple_c_name(callee_tuple);
                free_type(callee_tuple);
                resolved = 1;
            } else if (callee_ret) {
                if (callee_ret->node_type && callee_ret->node_type->kind != TYPE_UNKNOWN) {
                    ret_type = get_c_type(callee_ret->node_type);
                    resolved = 1;
                } else if (callee_ret->type == AST_IDENTIFIER && callee_ret->value) {
                    ret_type = lookup_var_c_type(gen, callee_ret->value,
                                                 gen->closures[cj].parent_func);
                    resolved = 1;
                }
            }
            break;
        }
    }
    if (!resolved && ret_expr) {
        if (ret_expr->node_type && ret_expr->node_type->kind != TYPE_UNKNOWN) {
            ret_type = get_c_type(ret_expr->node_type);
        } else if (ret_expr->type == AST_IDENTIFIER && ret_expr->value) {
            /* The closure's OWN parameters come first: `|x: ptr| { return x }`
             * returns the parameter, which lives in the closure's signature,
             * not in the parent function's scope. Without this the parent
             * lookup misses and the signature defaults to `int`, truncating a
             * returned pointer at the ABI boundary (the closure compiles, the
             * caller silently gets 32 bits of a 64-bit value). */
            for (int pi = 0; pi < closure->child_count; pi++) {
                ASTNode* p = closure->children[pi];
                if (p && p->type == AST_CLOSURE_PARAM && p->value &&
                    strcmp(p->value, ret_expr->value) == 0) {
                    if (p->node_type) ret_type = get_c_type(p->node_type);
                    resolved = 1;
                    break;
                }
            }
            if (!resolved) {
                ret_type = lookup_var_c_type(gen, ret_expr->value, parent_func);
            }
        }
    }
    /* Mixed returns: one string-typed return site makes this a string
     * closure whatever the first site was typed (see any_return_is_string).
     * A `void*` first site is an AetherString from a `-> ptr` builtin, which
     * the uniform-heap wrap copies out by its header, so `const char*` is
     * correct for both. */
    if (strcmp(ret_type, "const char*") != 0 && body_check &&
        any_return_is_string(body_check)) {
        ret_type = "const char*";
    }
    return ret_type;
}

// True when a captured variable is PROMOTED: the closure assigns to it, so
// it lives in a reference-counted heap cell the env points at (#2019). The
// env field is `ctype*`, the env takes a reference when it is built and
// gives it back in its destructor.
static int capture_is_promoted(CodeGenerator* gen, const char* name,
                               const char* parent_func) {
    char** promoted = NULL;
    int promoted_count = 0;
    get_promoted_names_for_func(gen, parent_func, &promoted, &promoted_count);
    for (int p = 0; p < promoted_count; p++) {
        if (promoted[p] && strcmp(promoted[p], name) == 0) return 1;
    }
    return 0;
}

// True when a captured variable is a READ-ONLY string capture — the case
// whose env store must go through aether_str_capture() so the env owns a
// reference (asks/closure-captured-heap-string-dangles.md: the enclosing
// scope releases its own reference on loop-carried reassignment and at
// scope exit, so a borrowed pointer dangles by the time a stored closure
// fires). Promoted (assigned-to) captures share a heap cell — the env
// field is `ctype*` and must NOT be routed through the string retain.
static int capture_is_retained_string(CodeGenerator* gen, const char* name,
                                      const char* parent_func) {
    if (capture_is_promoted(gen, name, parent_func)) return 0;
    const char* ctype = lookup_var_c_type(gen, name, parent_func);
    return ctype && (strcmp(ctype, "const char*") == 0 ||
                     strcmp(ctype, "char*") == 0);
}

/* #2494: a captured closure VALUE (not a promoted closure cell). The env
 * copies the `_AeClosure`, so it takes a reference to that closure's env
 * when it is built and gives it back in its destructor, as it does for a
 * string or a cell: the captured env then lives as long as either holder,
 * whoever frees first. */
static int capture_is_closure_value(CodeGenerator* gen, const char* name,
                                    const char* parent_func) {
    if (capture_is_promoted(gen, name, parent_func) ||
        capture_sized_array_type(gen, name, parent_func)) return 0;
    const char* ctype = lookup_var_c_type(gen, name, parent_func);
    return ctype && strcmp(ctype, "_AeClosure") == 0;
}

/* #2504: a captured struct VALUE (not a promoted struct cell) whose type
 * owns heap strings: the struct's name, else NULL. The env must hold a copy
 * with strings of its own (`_aether_copy_<Name>`) and destroy it in its destructor.
 * A plain copy shared the declaring scope's strings, which its destroy frees
 * while a returned or stored closure still reads them. */
static const char* capture_owning_struct(CodeGenerator* gen, const char* name,
                                         const char* parent_func) {
    if (capture_is_promoted(gen, name, parent_func) ||
        capture_sized_array_type(gen, name, parent_func)) return NULL;
    const char* ctype = lookup_var_c_type(gen, name, parent_func);
    if (!ctype) return NULL;
    Type t;
    memset(&t, 0, sizeof(t));
    t.kind = TYPE_STRUCT;
    t.struct_name = (char*)ctype;
    return struct_owning_strings(gen, &t);
}

/* #2463: a parameter of `closure` that a closure nested in it writes. The
 * nesting closure owns the shared cell (promote_up_from stops at the scope
 * declaring the name), so it takes the value as `_param_<name>` and the body
 * declares the cell under the plain name, as a function does for its own
 * promoted parameters (codegen_func.c). */
static int closure_param_is_promoted(CodeGenerator* gen, ASTNode* closure,
                                     const char* name) {
    char own_scope[64];
    closure_scope_name(closure, own_scope, sizeof(own_scope));
    return capture_is_promoted(gen, name, own_scope);
}

// Emit just the signature (no trailing `;` or `{`) of a closure function.
// Caller appends `;\n` for forward decls or ` {\n` for bodies.
//
// A parameter is a VALUE name: it is spelled with safe_value_name, the same
// mangling every reference in the body gets, so the two agree. This used
// to go through safe_c_name — the FUNCTION-name mangler, whose list also
// carries libc symbols — so `|index: int|` declared `ae_index` while the
// body read `index` (#2087): libc's index() on Linux, undeclared on
// Windows. A C parameter may shadow a libc function; only keywords need
// the rename.
/* `definition`: the parameters are the body's, and one its `try` writes is
 * volatile (#2690), as a function's is; the prototype leaves them plain,
 * which C counts as the same type. */
static void emit_closure_signature(CodeGenerator* gen, int ci, const char* ret_type,
                                   int definition) {
    int id = gen->closures[ci].id;
    ASTNode* closure = gen->closures[ci].closure_node;
    /* The env comes in as `void*`, the type every call through a closure
     * value (`call(f, ...)`) casts the function to, and the body names it
     * typed in its first line. Declared typed here, the function and
     * the pointer it is called through had different types: undefined in
     * C, and what clang's -fsanitize=function (in -fsanitize=undefined
     * since clang 17) stops on. */
    fprintf(gen->output, "static %s _closure_fn_%d(void* _ae_env_p", ret_type, id);
    for (int i = 0; i < closure->child_count; i++) {
        ASTNode* p = closure->children[i];
        if (p && p->type == AST_CLOSURE_PARAM) {
            const char* ptype = "int";
            if (p->node_type) {
                ptype = get_c_type(p->node_type);
            }
            if (is_sized_array_param(p->node_type)) {
                /* #2516: copied into the body's own array (or a cell). */
                fprintf(gen->output, ", ");
                emit_sized_array_param_declarator(gen, p->node_type, p->value);
            } else if (closure_param_is_promoted(gen, closure, p->value)) {
                fprintf(gen->output, ", %s _param_%s", ptype, p->value);
            } else {
                const char* vq = definition ? try_volatile_qual_for(gen, p->value) : "";
                fprintf(gen->output, ", %s %s", volatile_decl_type(vq, ptype),
                        safe_value_name(p->value));
            }
        }
    }
    fprintf(gen->output, ")");
}

// Emit the env typedef for a closure.
static void emit_closure_env_typedef(CodeGenerator* gen, int ci) {
    int id = gen->closures[ci].id;
    char** captures = gen->closures[ci].captures;
    int cap_count = gen->closures[ci].capture_count;
    const char* parent_func = gen->closures[ci].parent_func;
    /* Captured-variable C names are emitted RAW throughout the closure
     * lowering — env struct field, prologue alias, `_aether_make_
     * closure` param, the `_ae_ce->field = value` stores, and the
     * construction-site argument. They must NOT go through
     * `safe_c_name`: that helper renames libc-colliding identifiers
     * (`dup`, `read`, `bind`, …) and is correct for *function* symbols
     * (link collisions), but a captured variable is referenced raw
     * everywhere else — its parent-scope declaration and the closure
     * body's use site both emit the plain name. Applying `safe_c_name`
     * on only some of the capture sites produced a half-renamed
     * `ae_dup` (struct field + make-param) against a raw `dup` (parent
     * value + body use) — `error: 'ae_dup' undeclared`. A captured
     * variable named `dup` is a perfectly legal C struct field / local
     * / parameter (no link symbol involved), so raw is both correct
     * and consistent. See new_string_len_something.md §3. */
    fprintf(gen->output, "typedef struct {\n");
    /* The head (_AeEnvHead): the destructor (#1398), so a runtime owner
       (list_free, the worker pool) can release a captured env it has no type
       for, then the reference count (#2494), one per holder: the value's
       owner, and every env that captured it. Spelled by the macro from
       aether_closure_abi.h, the one definition aether_closure_new() builds
       an env from too (#3622). */
    fprintf(gen->output, "    _AE_ENV_HEAD_FIELDS\n");
    if (cap_count == 0) {
        fprintf(gen->output, "    int _dummy;\n");
    } else {
        for (int i = 0; i < cap_count; i++) {
            const char* ctype = lookup_var_c_type(gen, captures[i], parent_func);
            Type* arr = capture_sized_array_type(gen, captures[i], parent_func);
            if (capture_is_promoted(gen, captures[i], parent_func)) {
                const char* cell = promoted_cell_pointer(ctype, captures[i]);
                fprintf(gen->output, "    %s;\n", cell);
            } else if (arr) {
                fprintf(gen->output, "    %s %s[%d];\n",
                        get_c_type(arr->element_type), captures[i], arr->array_size);
            } else {
                fprintf(gen->output, "    %s %s;\n", ctype, captures[i]);
            }
        }
    }
    fprintf(gen->output, "} _closure_env_%d;\n\n", id);

    /* The env owns a reference per retained-string capture (#1398), per
       promoted cell (#2019) and per captured closure value (#2494), and a
       copy of each captured struct's strings (#2504), so
       teardown has to be member-aware: each is given back here, and a cell
       or a captured env is freed by whichever holder releases last. The env
       itself is reference-counted too (#2494): an env that captured this
       closure holds a reference, so this destructor is a release and only
       the last one tears the env down. The teardown runs through
       aether_teardown, which queues it when another env's teardown reaches
       it: a chain of closures each holding the one before is torn down in
       constant stack. */
    fprintf(gen->output, "static void _closure_env_%d_teardown(void* _ae_p);\n", id);
    fprintf(gen->output, "static AETHER_MAYBE_UNUSED void _closure_env_%d_free(void* _ae_p) {\n", id);
    fprintf(gen->output, "    if (!_ae_p) return;\n");
    fprintf(gen->output, "    _closure_env_%d* _ae_ce = (_closure_env_%d*)_ae_p;\n", id, id);
    fprintf(gen->output, "    if (atomic_fetch_sub_explicit(&_ae_ce->_ae_refs, 1, memory_order_acq_rel) != 1) return;\n");
    fprintf(gen->output, "    _ae_ce->_ae_dtor = _closure_env_%d_teardown;\n", id);
    fprintf(gen->output, "    aether_teardown(_ae_p);\n");
    fprintf(gen->output, "}\n\n");
    fprintf(gen->output, "static void _closure_env_%d_teardown(void* _ae_p) {\n", id);
    fprintf(gen->output, "    _closure_env_%d* _ae_ce = (_closure_env_%d*)_ae_p;\n", id, id);
    /* Where the releases start: an env with nothing to release reads no
     * field, and `_ae_ce` unread is -Wunused-variable under -Wall. */
    long releases_at = ftell(gen->output);
    {
        for (int i = 0; i < cap_count; i++) {
            int promoted = capture_is_promoted(gen, captures[i], parent_func);
            if (capture_is_closure_value(gen, captures[i], parent_func)) {
                fprintf(gen->output, "    _aether_closure_env_release(_ae_ce->%s.env);\n", captures[i]);
                continue;
            }
            /* #2921: the env's copy of a tuple, an optional or an array
             * holds a reference to each part (capture_take). */
            Type* ct = capture_composite_type(gen, captures[i], parent_func);
            if (ct) {
                own_emit_part(gen, ct, cg_internf("_ae_ce->%s", captures[i]), OWN_DROP);
                continue;
            }
            const char* owning = capture_owning_struct(gen, captures[i], parent_func);
            if (owning) {
                fprintf(gen->output, "    _aether_drop_%s(&_ae_ce->%s);\n", owning, captures[i]);
                continue;
            }
            if (!promoted && !capture_is_retained_string(gen, captures[i], parent_func)) continue;
            if (promoted) {
                /* A string cell owns its heap string and a struct cell the
                 * struct's owned fields: the last releaser frees them. */
                const char* release_fn =
                    promoted_cell_release_fn(gen, lookup_var_c_type(gen, captures[i], parent_func));
                fprintf(gen->output, "    %s(_ae_ce->%s);\n", release_fn, captures[i]);
            } else {
                fprintf(gen->output, "    aether_string_release_captured(_ae_ce->%s);\n", captures[i]);
            }
        }
    }
    if (releases_at < 0 || ftell(gen->output) == releases_at)
        fprintf(gen->output, "    (void)_ae_ce;\n");
    fprintf(gen->output, "    free(_ae_p);\n");
    fprintf(gen->output, "}\n\n");
}

// Emit all hoisted closure environment structs and static functions.
// Two passes: pass 1 emits every env typedef and every function
// prototype so a closure body can reference a later-numbered closure
// (e.g. when an inline `|a,b| { ... }` lambda is passed as an argument
// inside the outer closure's body). Pass 2 emits bodies + MSVC
// constructor helpers.
/* Pass 1 only: env typedefs + forward declarations.
 *
 * Split out from the bodies so the two halves can straddle the message
 * definitions. A closure body containing `a ? Msg {}` lowers through the
 * codegen message registry, which is not populated until the
 * AST_MESSAGE_DEFINITION arm runs — so emitting bodies before that arm
 * produced an "unknown message type" error comment where the expression
 * belonged, and the C compiler stopped at "expected expression before
 * ';'". The declarations
 * have no such dependency, so they stay early (other emitted code
 * references them) while the bodies move after the messages. (#1626) */
/* The parameter list of `_aether_make_env_<id>`, the non-GCC constructor
 * of closure `ci`'s environment (one argument per capture): shared by
 * its prototype (emit_closure_declarations) and its definition
 * (emit_closure_definitions), which must agree. A promoted capture arrives
 * as the cell pointer, `ctype*`, which is also what the env field is. A
 * fixed-size array arrives as a pointer to its elements (#2464), read only
 * and volatile: an array a `try` body writes has volatile elements, which a
 * plain pointer would not accept (#2691), and a plain array converts to it
 * as well. */
static void emit_make_closure_params(CodeGenerator* gen, int ci) {
    char** captures = gen->closures[ci].captures;
    int cap_count = gen->closures[ci].capture_count;
    const char* parent_func = gen->closures[ci].parent_func;
    for (int i = 0; i < cap_count; i++) {
        if (i > 0) fprintf(gen->output, ", ");
        const char* ctype = lookup_var_c_type(gen, captures[i], parent_func);
        Type* arr = capture_sized_array_type(gen, captures[i], parent_func);
        if (arr && !capture_is_promoted(gen, captures[i], parent_func)) {
            fprintf(gen->output, "%s const volatile* %s", get_c_type(arr->element_type),
                    captures[i]);
            continue;
        }
        if (capture_is_promoted(gen, captures[i], parent_func)) {
            const char* cell = promoted_cell_pointer(ctype, captures[i]);
            fprintf(gen->output, "%s", cell);
            continue;
        }
        fprintf(gen->output, "%s %s", ctype, captures[i]);
    }
}

void emit_closure_declarations(CodeGenerator* gen) {
    for (int ci = 0; ci < gen->closure_count; ci++) {
        emit_closure_env_typedef(gen, ci);
        /* #2501: a tuple result's typedef precedes the prototype. */
        Type* tuple = closure_tuple_return_type(gen->closures[ci].closure_node);
        if (tuple) {
            ensure_tuple_typedef(gen, tuple);
            free_type(tuple);
        }
        const char* ret_type = resolve_closure_return_type(gen, ci);
        emit_closure_signature(gen, ci, ret_type, 0);
        fprintf(gen->output, ";\n");
        /* #2528: the non-GCC constructor is defined with the bodies, after
         * the functions that build the closure; without this prototype a
         * capturing closure made in a function did not compile on that
         * path (an implicit declaration, then conflicting types). */
        if (gen->closures[ci].capture_count > 0) {
            fprintf(gen->output, "#if !AETHER_GCC_COMPAT\nstatic void* _aether_make_env_%d(",
                    gen->closures[ci].id);
            emit_make_closure_params(gen, ci);
            fprintf(gen->output, ");\n#endif\n");
        }
    }
    if (gen->closure_count > 0) fprintf(gen->output, "\n");
}

void emit_closure_definitions(CodeGenerator* gen) {
    /* A closure body is not a continuation of whatever function was
     * emitted last, so it must not inherit that function's return type.
     * gen->current_func_return_type feeds the `_ae_builder_ret` type in
     * return lowering; leaving a stale value there made a closure that
     * `return 0`s emit `_tuple_int_string _ae_builder_ret = 0;` when the
     * previously-emitted function happened to return a tuple.
     *
     * This was latent while bodies were emitted before the top-level
     * function loop (the field was still NULL then). Moving them after
     * the message definitions for #1626 exposed it, so it is saved and
     * cleared here rather than relying on emission position. */
    Type* saved_ret = gen->current_func_return_type;
    gen->current_func_return_type = NULL;
    const char* saved_origin = gen->current_origin_module;

    // Pass 2: bodies and constructors.
    for (int ci = 0; ci < gen->closure_count; ci++) {
        int id = gen->closures[ci].id;
        ASTNode* closure = gen->closures[ci].closure_node;
        char** captures = gen->closures[ci].captures;
        int cap_count = gen->closures[ci].capture_count;
        const char* parent_func = gen->closures[ci].parent_func;
        /* The body reaches the globals its function does: in a function
         * merged from a module, a name the program also declares as a
         * `var` is the closure's own local (is_module_global_var). Emitted
         * after every function, it read them as the program's. */
        gen->current_origin_module = gen->closures[ci].origin_module;

        // Look up the parent function's promoted names — captures matching
        // them get a pointer-typed env slot and pointer-typed body alias.
        char** parent_promoted = NULL;
        int parent_promoted_count = 0;
        get_promoted_names_for_func(gen, parent_func, &parent_promoted, &parent_promoted_count);

        // This closure's own scope name — a closure nested inside it records
        // promotions of ITS locals here.
        char own_scope[64];
        closure_scope_name(closure, own_scope, sizeof(own_scope));

        // Find body first so we can detect which captures are mutated.
        ASTNode* body = NULL;
        for (int i = closure->child_count - 1; i >= 0; i--) {
            if (closure->children[i] && closure->children[i]->type == AST_BLOCK) {
                body = closure->children[i];
                break;
            }
        }

        /* #2690: the closure is a C function of its own, and so is the set
         * of names its `try` bodies write: marked before its parameters are
         * declared, and nobody else's (the last function's, or a sibling
         * closure's, made unrelated locals volatile). */
        TryClobberedSet outer_try_set;
        save_try_clobbered_vars(gen, &outer_try_set);
        mark_try_clobbered_vars(gen, body);

        const char* ret_type = resolve_closure_return_type(gen, ci);
        /* #3811: the type its returns hold their result in. */
        gen->closure_ret_ct = cg_intern(ret_type);
        restore_fnptr_scope_for_closure(gen, parent_func);
        emit_closure_signature(gen, ci, ret_type, 1);
        fprintf(gen->output, " {\n");
        fprintf(gen->output, "    _closure_env_%d* _ae_env = (_closure_env_%d*)_ae_env_p;\n"
                             "    (void)_ae_env;\n",
                gen->closures[ci].id, gen->closures[ci].id);
        /* --stack-check, as at a function's entry (emit_entry_checks): a
         * closure calls itself through a variable or a list that holds it.
         * It has no name, so its place is given. */
        if (gen->stack_check && calls_anything(body)) {
            fprintf(gen->output, "    AETHER_STACK_CHECK(\"the closure at \" ");
            emit_slice_diag_file(gen, closure);
            fprintf(gen->output, " \":%d\");\n", closure->line);
        }
        gen->in_string_closure = strcmp(ret_type, "const char*") == 0;
        /* #2501: a multi-value return builds the closure's tuple. */
        Type* closure_ret_tuple = closure_tuple_return_type(closure);
        gen->current_func_return_type = closure_ret_tuple;
        /* An optional result is its caller's as a function's is: each
         * return hands over a reference of its own (emit_opt_string_return,
         * emit_composite_passthrough_return). With no result type here, a
         * `return r` of an optional local was copied bare and then dropped
         * by the local's exit release, and the caller read a freed string
         * or slice. Only an optional: the closures' other results keep the
         * lowering they had. The type is the AST's, not freed here. */
        if (!closure_ret_tuple && body) {
            ASTNode* first_ret = find_first_return_expr(body);
            if (first_ret && first_ret->node_type &&
                first_ret->node_type->kind == TYPE_OPTIONAL &&
                first_ret->node_type->element_type &&
                first_ret->node_type->element_type->kind != TYPE_UNKNOWN)
                gen->current_func_return_type = first_ret->node_type;
        }

        // Partition captures into mutated (env-backed), promoted (heap cell
        // alias), and read-only (value alias).
        // - Promoted: parent function has this name in its promoted set.
        //   Env slot is already `T*`; prologue aliases as `T* name`;
        //   reads/writes in body dereference (is_promoted_capture path).
        // - Env-backed (pre-Route-1 path): assigned-to in body but NOT
        //   promoted. Skip the alias and route writes through _ae_env->. Only
        //   fires when a closure writes a capture that isn't promoted
        //   in its parent — shouldn't happen after Route 1, but kept as
        //   a safety net.
        // - Read-only: value-typed alias `T name = _ae_env->name;`.
        char** env_captures = NULL;
        int env_capture_count = 0;
        if (body && cap_count > 0) {
            env_captures = malloc(cap_count * sizeof(char*));
            for (int i = 0; i < cap_count; i++) {
                int is_promoted_for_parent = 0;
                for (int p = 0; p < parent_promoted_count; p++) {
                    if (parent_promoted[p] && strcmp(parent_promoted[p], captures[i]) == 0) {
                        is_promoted_for_parent = 1;
                        break;
                    }
                }
                if (is_assigned_to(body, captures[i]) && !is_promoted_for_parent) {
                    env_captures[env_capture_count++] = captures[i];
                }
            }
        }

        // Emit capture aliases.
        const char** alias_caps = NULL;
        int alias_cap_count = 0;
        for (int i = 0; i < cap_count; i++) {
            int is_env_backed = 0;
            for (int j = 0; j < env_capture_count; j++) {
                if (env_captures[j] == captures[i]) { is_env_backed = 1; break; }
            }
            if (is_env_backed) continue;
            int is_promoted_for_parent = 0;
            for (int p = 0; p < parent_promoted_count; p++) {
                if (parent_promoted[p] && strcmp(parent_promoted[p], captures[i]) == 0) {
                    is_promoted_for_parent = 1;
                    break;
                }
            }
            const char* ctype = lookup_var_c_type(gen, captures[i], parent_func);
            Type* arr = capture_sized_array_type(gen, captures[i], parent_func);
            if (is_promoted_for_parent) {
                // Pointer alias: body reads/writes dereference through the
                // AST_IDENTIFIER emit path when the name is in
                // current_promoted_captures.
                const char* cell = promoted_cell_pointer(ctype, captures[i]);
                fprintf(gen->output, "    %s = _ae_env->%s;\n", cell, captures[i]);
            } else if (arr) {
                // #2464: the env holds the array; the body indexes it in
                // place through an element pointer, as C passes an array.
                fprintf(gen->output, "    %s* %s = _ae_env->%s;\n",
                        get_c_type(arr->element_type), captures[i], captures[i]);
            } else {
                fprintf(gen->output, "    %s %s = _ae_env->%s;\n",
                        ctype, captures[i], captures[i]);
                alias_caps = aether_xrealloc(alias_caps, sizeof(char*) * (size_t)(alias_cap_count + 1));
                alias_caps[alias_cap_count++] = captures[i];
            }
        }
        if (!body) {
            free(alias_caps);
            alias_caps = NULL;
            alias_cap_count = 0;
        }

        if (body) {
            gen->indent_level = 1;
            // Closures called from trailing blocks need builder context injection
            // for _ctx: ptr functions. Set the flag so codegen injects _aether_ctx_get().
            gen->in_trailing_block++;
            // Save and reset the declared-vars set so closure body declarations
            // don't bleed into sibling closures or the outer function body.
            // We then register the promoted captures (they're "declared" via
            // the prologue alias) plus any closure params.
            char** prev_declared = gen->declared_vars;
            Type** prev_declared_types = gen->declared_var_types;
            int prev_declared_count = gen->declared_var_count;
            StrMap prev_declared_index = gen->declared_index;
            StrMap prev_static_arrays = gen->static_arrays;
            gen->declared_vars = NULL;
            gen->declared_var_types = NULL;
            gen->declared_var_count = 0;
            strmap_init(&gen->declared_index);
            strmap_init(&gen->static_arrays);
            /* #2124: the closure body is a C function of its own; its
             * hoisted locals join over ITS bindings, not the enclosing
             * function's. */
            ASTNode* prev_hoist_scope = gen->hoist_scope_body;
            gen->hoist_scope_body = body;
            // Same reset for the heap-string set. Each closure body is
            // its own C function and hoists its own string locals, so a
            // name marked in a sibling closure or the enclosing function
            // must not carry over.
            char** prev_heap = gen->heap_string_vars;
            int prev_heap_count = gen->heap_string_var_count;
            int* prev_heap_depths = gen->heap_string_var_try_depths;
            gen->heap_string_vars = NULL;
            gen->heap_string_var_count = 0;
            gen->heap_string_var_try_depths = NULL;
            /* The seq escape set belongs to the body too, as a function
             * clears it at its start (codegen_func.c). */
            char** prev_captured = gen->captured_string_params;
            int prev_captured_count = gen->captured_string_param_count;
            gen->captured_string_params = NULL;
            gen->captured_string_param_count = 0;
            /* Track the closure as the current function so
             * body-structural queries (current_fn_body_block) resolve a
             * value identifier against the closure's own body, not the
             * enclosing function's. */
            ASTNode* prev_current_function = gen->current_function;
            gen->current_function = closure;
            /* #2513: the closure's own variables, and through its captures
             * the enclosing scope's. */
            char own_var_scope[64];
            closure_scope_name(closure, own_var_scope, sizeof(own_var_scope));
            const char* prev_closure_var_scope = gen->closure_var_scope;
            gen->closure_var_scope = own_var_scope;
            // Publish env-backed captures so generate_statement routes writes
            // through _ae_env-> instead of a local alias.
            char** prev_env = gen->current_env_captures;
            int prev_env_count = gen->current_env_capture_count;
            gen->current_env_captures = env_captures;
            gen->current_env_capture_count = env_capture_count;
            const char** prev_alias = gen->current_alias_captures;
            int prev_alias_count = gen->current_alias_capture_count;
            gen->current_alias_captures = alias_caps;
            gen->current_alias_capture_count = alias_cap_count;
            // Publish promoted names visible to this closure body so
            // reads/writes dereference through the pointer alias we just
            // emitted above.
            //
            // Two sources, and they behave differently:
            //  - the PARENT scope's promoted names: they arrive as `T*` env
            //    slots with a `T* name = _ae_env->name;` prologue alias, and are
            //    pre-marked declared below. One this closure's own parameter
            //    shadows is not the parent's variable here, and is skipped;
            //  - this closure's OWN promoted names (recorded against its
            //    `__closure_<ptr>` scope because a closure nested inside it
            //    writes one of its locals or parameters): they go into the
            //    promoted set, so reads and writes dereference, and get no
            //    prologue alias. A local's cell is minted by the ordinary
            //    declaration path; a parameter's right after enter_scope
            //    below (#2463).
            char** own_promoted = NULL;
            int own_promoted_count = 0;
            get_promoted_names_for_func(gen, own_scope, &own_promoted, &own_promoted_count);
            char** body_promoted = NULL;
            int body_promoted_count = 0;
            if (parent_promoted_count + own_promoted_count > 0) {
                body_promoted = malloc((parent_promoted_count + own_promoted_count) * sizeof(char*));
                for (int p = 0; p < parent_promoted_count; p++) {
                    if (!parent_promoted[p]) continue;
                    if (is_closure_param(closure, parent_promoted[p])) continue;
                    // A parent-promoted name is a promoted capture of THIS
                    // closure only if the closure actually captures it — i.e.
                    // it has the `T* name = _ae_env->name;` prologue alias emitted
                    // above. A parent-promoted name the closure does NOT capture
                    // is either unused here or SHADOWED by a same-named local of
                    // this closure's own body; inheriting it would (a) put a
                    // dereferencing `*name` promoted-write on that own local and
                    // (b) mark it pre-declared, so the local is never minted and
                    // the emitted C references an undeclared name. Exclude it so
                    // the own local declares normally.
                    int captured = 0;
                    for (int c = 0; c < cap_count; c++) {
                        if (captures[c] && strcmp(captures[c], parent_promoted[p]) == 0) {
                            captured = 1; break;
                        }
                    }
                    if (!captured) continue;
                    body_promoted[body_promoted_count++] = parent_promoted[p];
                }
                for (int p = 0; p < own_promoted_count; p++) {
                    if (!own_promoted[p]) continue;
                    int dup = 0;
                    for (int q = 0; q < body_promoted_count; q++) {
                        if (strcmp(body_promoted[q], own_promoted[p]) == 0) { dup = 1; break; }
                    }
                    if (!dup) body_promoted[body_promoted_count++] = own_promoted[p];
                }
            }
            char** prev_promoted = gen->current_promoted_captures;
            int prev_promoted_count = gen->current_promoted_capture_count;
            gen->current_promoted_captures = body_promoted;
            gen->current_promoted_capture_count = body_promoted_count;
            // Mark promoted captures as already-declared in this local scope
            // so writes in the body hit the reassignment branch (emits
            // *name = ...) rather than trying to declare+malloc again.
            // The prologue alias `T* name = _ae_env->name;` is the declaration —
            // so only names this closure actually captures are pre-declared.
            // A parent-promoted name the closure does NOT capture has no alias
            // and may be shadowed by a same-named own local, which must declare
            // normally (see the body_promoted filter above).
            for (int p = 0; p < parent_promoted_count; p++) {
                if (!parent_promoted[p]) continue;
                int captured = 0;
                for (int c = 0; c < cap_count; c++) {
                    if (captures[c] && strcmp(captures[c], parent_promoted[p]) == 0) {
                        captured = 1; break;
                    }
                }
                if (!captured) continue;
                /* #2474: an array cell records its type, for a whole-array
                 * store in the body (emit_cell_array_store). */
                Type* arr = capture_sized_array_type(gen, parent_promoted[p], parent_func);
                if (arr) mark_var_declared_typed(gen, parent_promoted[p], arr);
                else mark_var_declared(gen, parent_promoted[p]);
            }
            /* A read-only capture is a binding of this body as well: the
             * prologue's `T name = _ae_env->name;` declares it, as the C
             * signature declares a parameter. Codegen asks "is there a
             * top-level function by this name?" in several places (a `fn`
             * argument, a store, a ptr slot) and each defers to a local
             * binding first through is_var_declared, so an unregistered
             * capture lost to a same-named function: the closure passed the
             * function's bare adapter on in place of the enclosing scope's
             * value, env and all. Inside a closure the local must win
             * exactly as it does outside one (#1657's scope rule). */
            for (int a = 0; a < alias_cap_count; a++)
                if (alias_caps[a] && !is_var_declared(gen, alias_caps[a]))
                    mark_var_declared(gen, alias_caps[a]);
            /* #2462: the closure's parameters are declared by its C
             * signature, the way a function's are (codegen_func.c), so an
             * assignment to one in the body is a reassignment rather than a
             * redeclaration, and the heap-string hoist skips them. */
            for (int i = 0; i < closure->child_count; i++) {
                ASTNode* p = closure->children[i];
                if (!p || p->type != AST_CLOSURE_PARAM || !p->value) continue;
                /* #2516: an array parameter records its type. */
                if (is_sized_array_param(p->node_type))
                    mark_var_declared_typed(gen, p->value, p->node_type);
                else
                    mark_var_declared(gen, p->value);
            }
            /* A closure body is its own C function — it needs the same
             * heap-string lifecycle as a top-level function, or heap
             * locals it mints (e.g. `trimmed = string.trim(out)`) leak
             * when the closure returns. Hoist the string locals and push
             * the scope-exit releases; exit_scope below emits them (and
             * the per-return emit_all_defers handles explicit returns). Balanced
             * enter/exit_scope keeps the defer stack closure-local. */
            enter_scope(gen);
            /* #2463: the cell for each parameter a nested closure writes,
             * seeded from `_param_<name>` (emit_closure_signature). After
             * enter_scope, so its release lands in this closure's scope. */
            for (int i = 0; i < closure->child_count; i++) {
                ASTNode* p = closure->children[i];
                if (!p || p->type != AST_CLOSURE_PARAM || !p->value) continue;
                if (!closure_param_is_promoted(gen, closure, p->value)) {
                    /* #2516: an array parameter's own copy. */
                    if (is_sized_array_param(p->node_type)) {
                        print_indent(gen);
                        emit_sized_array_param_copy(gen, p->node_type, p->value, body);
                    }
                    continue;
                }
                const char* param_cname = cg_internf("_param_%s", p->value);
                print_indent(gen);
                emit_promoted_param_cell(gen, p->value,
                                         p->node_type ? get_c_type(p->node_type) : "int",
                                         param_cname, p->line, p->column);
            }
            /* R3: a struct parameter borrows the caller's value, as a
             * function's does (codegen_func.c); one the body writes into, or
             * a promoted cell, is made a value of its own on entry. */
            for (int i = 0; i < closure->child_count; i++) {
                ASTNode* p = closure->children[i];
                if (!p || p->type != AST_CLOSURE_PARAM || !p->value) continue;
                const char* owning = struct_owning_strings(gen, p->node_type);
                if (!owning) {
                    if (!closure_param_is_promoted(gen, closure, p->value))
                        own_rebound_binding_take(gen, safe_value_name(p->value), p->node_type,
                                                 body, p->line, p->column);
                    continue;
                }
                /* A parameter named like a C keyword is renamed in the C
                 * signature and in the body (`volatile` is `ae_volatile`),
                 * so the walk, the capture and the destroy all use that
                 * name. */
                const char* cname = safe_value_name(p->value);
                if (closure_param_is_promoted(gen, closure, p->value)) {
                    const char* cell = cg_internf("(*%s)", p->value);
                    print_indent(gen);
                    fprintf(gen->output, "%s = _aether_copy_%s(%s);\n", cell, owning, cell);
                    continue;
                }
                if (!struct_param_written(body, cname)) continue;
                print_indent(gen);
                fprintf(gen->output, "%s = _aether_copy_%s(%s);\n", cname, owning, cname);
                push_struct_destroy_defer(gen, cname, p->node_type, p->line, p->column);
            }
            /* #2761: the `string?` pass too, in the order a function body
             * runs them (codegen_func.c). */
            hoist_heap_string_trackers(gen, body);
            hoist_opt_string_locals(gen, body);
            push_heap_string_exit_free_defers(gen, body);
            hoist_owned_locals(gen, body);   /* #3142 */
            for (int i = 0; i < body->child_count; i++) {
                generate_statement(gen, body->children[i]);
            }
            exit_scope(gen);
            gen->current_env_captures = prev_env;
            gen->current_env_capture_count = prev_env_count;
            gen->current_alias_captures = prev_alias;
            gen->current_alias_capture_count = prev_alias_count;
            free(alias_caps);
            gen->current_promoted_captures = prev_promoted;
            gen->current_promoted_capture_count = prev_promoted_count;
            free(body_promoted);
            // Free the body's declared_vars and restore the outer scope's set.
            clear_declared_vars(gen);
            gen->declared_vars = prev_declared;
            gen->declared_var_types = prev_declared_types;
            gen->declared_var_count = prev_declared_count;
            gen->declared_index = prev_declared_index;
            strmap_free(&gen->static_arrays);
            gen->static_arrays = prev_static_arrays;
            gen->hoist_scope_body = prev_hoist_scope;
            // Free this closure body's heap-string set and restore the
            // enclosing scope's (see the matching reset above).
            clear_heap_string_vars(gen);
            gen->heap_string_vars = prev_heap;
            gen->heap_string_var_count = prev_heap_count;
            gen->heap_string_var_try_depths = prev_heap_depths;
            clear_captured_string_params(gen);
            gen->captured_string_params = prev_captured;
            gen->captured_string_param_count = prev_captured_count;
            gen->current_function = prev_current_function;
            gen->closure_var_scope = prev_closure_var_scope;
            gen->in_trailing_block--;
            gen->indent_level = 0;
        }
        gen->in_string_closure = 0;
        gen->current_func_return_type = NULL;
        gen->closure_ret_ct = NULL;
        if (closure_ret_tuple) free_type(closure_ret_tuple);
        restore_try_clobbered_vars(gen, &outer_try_set);

        free(env_captures);

        fprintf(gen->output, "}\n\n");

        /* The env constructor for compilers without statement expressions
         * (MSVC, AETHER_GCC_COMPAT=0): it builds and returns the env, and
         * the closure literal wraps it in a compound literal (#2889). */
        if (cap_count > 0) {
            fprintf(gen->output, "#if !AETHER_GCC_COMPAT\n");
            fprintf(gen->output, "static void* _aether_make_env_%d(", id);
            emit_make_closure_params(gen, ci);
            fprintf(gen->output, ") {\n");
            fprintf(gen->output, "    _closure_env_%d* _ae_ce = (_closure_env_%d*)_aether_alloc(sizeof(_closure_env_%d), 0, \"out of memory allocating a closure environment\");\n", id, id, id);
            fprintf(gen->output, "    _ae_ce->_ae_dtor = _closure_env_%d_free;\n", id);
            fprintf(gen->output, "    atomic_init(&_ae_ce->_ae_refs, 1);\n");
            for (int i = 0; i < cap_count; i++) {
                if (capture_is_closure_value(gen, captures[i], parent_func)) {
                    /* env owns a reference to the captured env (#2494) */
                    fprintf(gen->output, "    _ae_ce->%s = %s; _aether_closure_env_retain(%s.env);\n",
                            captures[i], captures[i], captures[i]);
                } else if (capture_owning_struct(gen, captures[i], parent_func)) {
                    /* env owns a copy of the struct's strings (#2504), and
                     * what the copy holds is published */
                    fprintf(gen->output, "    _ae_ce->%s = _aether_copy_%s(%s);", captures[i],
                            capture_owning_struct(gen, captures[i], parent_func), captures[i]);
                    capture_publish(gen, captures[i], lookup_var_type(gen, captures[i], parent_func));
                    fprintf(gen->output, "\n");
                } else if (capture_is_promoted(gen, captures[i], parent_func)) {
                    /* env owns a reference to the shared cell (#2019) */
                    const char* cell = promoted_cell_pointer(lookup_var_c_type(gen, captures[i], parent_func),
                                                             NULL);
                    fprintf(gen->output, "    _ae_ce->%s = (%s)_aether_cell_retain(%s);\n",
                            captures[i], cell, captures[i]);
                } else if (capture_is_retained_string(gen, captures[i], parent_func)) {
                    /* env owns a reference — see aether_str_capture preamble */
                    const char* ctype = lookup_var_c_type(gen, captures[i], parent_func);
                    fprintf(gen->output, "    _ae_ce->%s = (%s)aether_str_capture(%s);\n",
                            captures[i], ctype, captures[i]);
                } else if (capture_sized_array_type(gen, captures[i], parent_func)) {
                    /* #2464: an array does not assign; copy its elements. */
                    fprintf(gen->output, "    ");
                    Type* sat = capture_sized_array_type(gen, captures[i], parent_func);
                    emit_capture_array_copy(gen, captures[i], captures[i], sat);
                    if (capture_composite_type(gen, captures[i], parent_func))
                        capture_take(gen, captures[i], sat);
                    fprintf(gen->output, "\n");
                } else {
                    fprintf(gen->output, "    _ae_ce->%s = %s;", captures[i], captures[i]);
                    Type* ct = capture_composite_type(gen, captures[i], parent_func);
                    if (ct) capture_take(gen, captures[i], ct);
                    fprintf(gen->output, "\n");
                }
            }
            fprintf(gen->output, "    return _ae_ce;\n");
            fprintf(gen->output, "}\n");
            fprintf(gen->output, "#endif\n\n");
        }
    }

    gen->current_func_return_type = saved_ret;
    gen->current_origin_module = saved_origin;
}

// Look up a message field definition by name. Returns NULL if missing.
MessageFieldDef* find_msg_field(MessageDef* msg_def, const char* name) {
    if (!msg_def || !name) return NULL;
    MessageFieldDef* f = msg_def->fields;
    while (f) {
        if (f->name && strcmp(f->name, name) == 0) return f;
        f = f->next;
    }
    return NULL;
}

/* The deep copy a string crossing an actor boundary gets (#466), into the
 * slot `lv` (`_msg.text`, `_ae_reply_val`). `init` is the expression the slot
 * was filled from: when it is an owned temporary (a call or interpolation
 * result held by nothing else), the temporary is freed once it is copied.
 * Nothing else frees it, so every such send leaked one string. */
/* Whether a string field's initializer is a fresh heap string the copy
 * takes the place of: the one list of such temporaries,
 * is_fresh_heap_string_temp. A list of its own here lacked an ask's string
 * reply and a fallible's `or`, and each such field leaked its temporary. */
static int message_string_init_owned(CodeGenerator* gen, ASTNode* init) {
    return is_fresh_heap_string_temp(gen, init);
}

void emit_message_string_copy(CodeGenerator* gen, const char* lv, ASTNode* init) {
    fprintf(gen->output, "%s = _aether_msg_str(%s, %d); ", lv, lv,
            message_string_init_owned(gen, init));
}

/* #3827: when `init`, a send's string field, is a receive arm's binding of
 * its message's string field at the binding's last use
 * (binding_read_is_last_use), the message place it views,
 * `_pattern-><field>`, which the send takes the reference out of; NULL
 * otherwise, and the field is copied as before. Taken, the place is left
 * empty, so the arm's release of the message releases nothing of it:
 * `_aether_msg_str(place, 1)` hands the reference over when its count is 1,
 * and else copies and releases the place's reference. The send reads the
 * place, not the binding, so what moves is what the place held. The take
 * comes after the send has read its target, which can panic (an index, a
 * call): a panic there finds the place still full, and the arm's release
 * gives the string back. */
const char* message_binding_move_place(CodeGenerator* gen, ASTNode* init) {
    if (!gen->msg_binding_body || !init || init->type != AST_IDENTIFIER || !init->value)
        return NULL;
    for (int i = 0; i < gen->msg_binding_count; i++) {
        if (strcmp(gen->msg_binding_names[i], init->value) != 0) continue;
        return binding_read_is_last_use(gen->msg_binding_body, init->value, init)
               ? cg_internf("_ae_pattern->%s", gen->msg_binding_fields[i]) : NULL;
    }
    return NULL;
}

/* #4294: the slices of the reply `lv` that view the handler's frame, given
 * storage of their own: a reply is read once its handler has ended. What a
 * send views stays shared, as a slice is anywhere: the receiver's stores show
 * in the sender's array. */
static void emit_reply_keeps(CodeGenerator* gen, ASTNode* message, const char* lv, TempSeq* s) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (!fi || fi->type != AST_FIELD_INIT || !fi->value || fi->child_count == 0) continue;
        Type* ft = message_field_type(gen->program, message->value, fi->value);
        const char* call = own_keep_call(gen, ft, cg_internf("%s.%s", lv, fi->value), "NULL");
        if (!call) continue;
        if (s) {
            seq_next(gen, s);
            fprintf(gen->output, "%s", call);
        } else {
            fprintf(gen->output, "%s; ", call);
        }
    }
}

/* The fields of message `lv`, built from the literal `message`, that its
 * sender still holds: every owning one but a string, which is a copy of its
 * own (#466). Each is published (#2919) before the message can reach the
 * receiving actor's thread, so both threads count what it holds atomically:
 * a tuple's string taken with a plain increment and released on two threads
 * at once lost a count, and the sender's last release freed it a second
 * time. As emit_message_array_fills does: parts of the sequence `s`, or
 * statements when it is NULL. A closure's environment is counted
 * atomically already. */
void emit_message_publishes(CodeGenerator* gen, ASTNode* message, const char* lv, TempSeq* s,
                            int reply) {
    if (reply) emit_reply_keeps(gen, message, lv, s);
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (!fi || fi->type != AST_FIELD_INIT || !fi->value || fi->child_count == 0) continue;
        Type* ft = message_field_type(gen->program, message->value, fi->value);
        if (!ft || ft->kind == TYPE_STRING || ft->kind == TYPE_FUNCTION ||
            !own_part_owns(gen, ft)) continue;
        const char* call = own_publish_call(gen, ft, cg_internf("%s.%s", lv, fi->value));
        if (!call) continue;
        if (s) {
            seq_next(gen, s);
            fprintf(gen->output, "%s", call);
        } else {
            fprintf(gen->output, "%s; ", call);
        }
    }
}

/* #3963: the C type a reply travels in, one rule for the replier
 * (AST_REPLY_STATEMENT) and the asker (AST_SEND_ASK): the value's own C
 * type, a message field's as the message declares it (`field_c_type`), an
 * expression reply's from its type `t`. Each side had a switch over scalar
 * kinds that gave every other kind `int`: a struct, a tuple or an optional
 * reply did not compile, and an f32 lost its fraction on the way. A fixed
 * array travels in its result struct (c_result_type), as a function returns
 * it, and a slice as the AetherSlice it is: both were read as an `int`, which
 * C refused. Where no reply was found nothing says what comes back: `int`,
 * as before. */
const char* reply_slot_c_type(int kind, Type* t, const char* field_c_type) {
    if (t && t->kind == TYPE_ARRAY) return c_result_type(t);
    if (kind == TYPE_ARRAY || kind == TYPE_UNKNOWN || kind == TYPE_VOID) return "int";
    if (field_c_type) return field_c_type;
    if (!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_VOID) return "int";
    return get_c_type(t);
}

/* #4295: the AetherReplyValue kind of a value of type `t`, as C text: what a
 * reply says it carries and an ask says it wants. A number's is taken from
 * `c_type` by the C compiler, which knows its size; a type with a layout of
 * its own goes by a hash of it, a pointer's odd. `value`, when given, is the
 * expression replied: `null`, `none` and `[]` are the zero of any type. */
const char* reply_kind_c(Type* t, const char* c_type, const ASTNode* value) {
    if (value && aether_reply_is_zero(value)) return "AETHER_REPLY_ZERO";
    if (strcmp(c_type, "int") == 0) return "AETHER_REPLY_NUMBER(int)";
    AetherReplyKindOf k = aether_reply_kind(t);
    switch (k.cls) {
        case REPLY_KIND_ZERO: return "AETHER_REPLY_ZERO";
        case REPLY_KIND_NUMBER: return cg_internf("AETHER_REPLY_NUMBER(%s)", c_type);
        case REPLY_KIND_PTR: return "AETHER_REPLY_PTR";
        case REPLY_KIND_ANY: return "AETHER_REPLY_ANY";
        default: break;
    }
    unsigned h = 2166136261u;
    for (const char* p = k.name; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    h = (h & ~1u) | 0x80000000u | (k.cls == REPLY_KIND_POINTER ? 1u : 0u);
    return cg_internf("0x%08xu", h);
}

/* The expression a message constructor gives field `name`, or NULL. */
ASTNode* message_field_init_expr(ASTNode* message, const char* name) {
    for (int i = 0; message && i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (fi && fi->type == AST_FIELD_INIT && fi->value && strcmp(fi->value, name) == 0) {
            return fi->child_count > 0 ? fi->children[0] : NULL;
        }
    }
    return NULL;
}

/* The C symbol a call to `func_name` is emitted as: the whole name, from
 * the extern table, the source or the intern table (#2539: a 256-byte copy
 * cut a longer one, so the call named a function nothing defined). */
const char* call_c_name(CodeGenerator* gen, const char* func_name) {
    /* #3849: a call to an @inline function that keeps an external symbol
     * names its always-inline body, which C puts at the call; the external
     * definition is for C callers and the function's address. */
    if (gen && gen->program) {
        ASTNode* def = find_function_definition_by_name(gen->program, codegen_normalise_callee(func_name));
        if (def && fn_inline_split(def)) return fn_inline_body_name(def);
        if (def && fn_own_body_split(gen, def)) return fn_own_body_name(def);   /* #4187 */
    }
    /* #2664: a @c_callback function is the C symbol its annotation binds
     * (#235), whatever it is called by: its own name, or `mod.f` from a
     * module importing it (the post-merge `<ns>_f`). A use of the name as a
     * value was emitted so already; a call was emitted by the Aether name,
     * which no definition carries when the annotation names a symbol. */
    const char* cb_sym = lookup_c_callback_symbol(gen, codegen_normalise_callee(func_name));
    if (cb_sym) return cb_sym;
    // Don't mangle extern functions: they refer to real C symbols.
    // For @extern("c_symbol") aether_name(...), translate the
    // Aether-side name to its bound C symbol. See #234.
    const char* mangled = is_extern_func(gen, func_name)
        ? lookup_extern_c_name(gen, func_name)
        : safe_c_name(func_name);
    const char* out = codegen_normalise_callee(mangled);
    /* #1383: substituting '_' for the dot assumes the C symbol is
       `<module>_<name>`. It is not when the export already carries
       the module (`intarr.intarr_new_raw`) or carries none
       (`os.aether_args_count`). Prefer the declared extern. */
    const char* qdot = strchr(func_name, '.');
    /* `<module>_<name>` may be an Aether wrapper rather than an
       extern; redirecting past it would call the raw extern and
       skip the wrapper's ownership handling. An `@extern("sym")` found
       under its own name is known too: `out` is its C symbol, which is no
       Aether name, and `math.floor` in a program with an `extern floor` of
       its own called that one (#4200). */
    int qknown = is_extern_func(gen, func_name) || is_extern_func(gen, out);
    if (!qknown && gen->program &&
        find_function_definition_by_name(gen->program, out)) {
        qknown = 1;
    }
    if (qdot && qdot[1] && !qknown) {
        const char* after = qdot + 1;
        if (is_extern_func(gen, after)) {
            const char* real = lookup_extern_c_name(gen, after);
            if (real) out = real;
        }
    }
    return out;
}

/* #2518: the container entry a call that stores a closure VALUE is lowered
 * to (closure_container_store_value): the owning add, set or put, whose
 * wrapper form returns the `"" | error` string. The value is at child
 * `val_idx`. */
typedef struct {
    const char* c_name;
    int val_idx;
    const char* owned;      /* the raw owning entry (returns int, or nothing) */
    const char* wrapper;    /* the string-returning form, NULL when `c_name` is raw */
} ClosureStoreEntry;

static const ClosureStoreEntry g_closure_store_entries[] = {
    { "list_add_raw",          1, "list_add_closure_owned", NULL },
    { "list_add",              1, "list_add_closure_owned", "_aether_list_add_closure" },
    { "list_add_string_owned", 1, "list_add_closure_owned", NULL },
    { "list_set",              2, "list_set_closure_owned", NULL },
    { "map_put_raw",           2, "map_put_closure_owned",  NULL },
    { "map_put",               2, "map_put_closure_owned",  "_aether_map_put_closure" },
    { "map_put_string_owned",  2, "map_put_closure_owned",  NULL },
};

static const ClosureStoreEntry* closure_store_entry(CodeGenerator* gen, ASTNode* call) {
    if (!gen || !call || call->type != AST_FUNCTION_CALL || !call->value) return NULL;
    const char* c_name = call_c_name(gen, call->value);
    for (size_t i = 0; i < sizeof(g_closure_store_entries) / sizeof(g_closure_store_entries[0]); i++) {
        const ClosureStoreEntry* e = &g_closure_store_entries[i];
        if (strcmp(c_name, e->c_name) == 0 && call->child_count == e->val_idx + 1) return e;
    }
    return NULL;
}

/* The argument a container store (a list add or set, a map put, their raw
 * and owned forms: the entries above, which the string routing below lowers
 * too) puts into its container, or -1 when `call` is none. The container
 * adopts a fresh string given there and takes a reference of its own to a
 * closure, so that argument is no temporary the call borrows (#3549). */
static int container_store_value_index(CodeGenerator* gen, ASTNode* call) {
    const ClosureStoreEntry* e = closure_store_entry(gen, call);
    return e ? e->val_idx : -1;
}

/* #2518: is `call` a list add or set, or a map put, that stores a closure
 * VALUE (`fn`-typed, not a raw fn-ptr)? Then the container takes a
 * reference of its own to the closure's env and releases it when the
 * element goes, so storing it there is no hand-off of the caller's
 * reference. Returns the stored value, else NULL. */
ASTNode* closure_container_store_value(CodeGenerator* gen, ASTNode* call) {
    const ClosureStoreEntry* e = closure_store_entry(gen, call);
    if (!e) return NULL;
    ASTNode* val = call->children[e->val_idx];
    /* `list.add(l, box_closure(f))` stores f as `list.add(l, f)` does: the
     * explicit box is the one the coercion would make. Stored as a raw
     * pointer, neither the box nor the env was ever reclaimed. */
    if (val && val->type == AST_FUNCTION_CALL && val->value &&
        strcmp(val->value, "box_closure") == 0 && val->child_count == 1) {
        val = val->children[0];
    }
    if (!val || !val->node_type || val->node_type->kind != TYPE_FUNCTION ||
        val->node_type->is_fnptr) return NULL;
    return val;
}

/* Emit the store of closure value `val` (closure_container_store_value) by
 * `call`. The value is heap-boxed (the fn -> ptr coercion) and the
 * container owns the box and a reference of its own to the env (#2518). A
 * closure literal or a handed-over one (#2506) has no reference but the
 * one it arrives with; the container takes its own, so that one is
 * released after the store. In a statement the drained-call form already
 * holds it in a temporary, which is released by the drain. */
static void emit_closure_container_store(CodeGenerator* gen, ASTNode* call, ASTNode* val,
                                         int discarded) {
    const ClosureStoreEntry* e = closure_store_entry(gen, call);
    const char* fn = e->wrapper ? e->wrapper : e->owned;
    int temp_val = !arg_drain_lookup(val) &&
        ((val->type == AST_CLOSURE && !(val->value && strcmp(val->value, "trailing") == 0)) ||
         call_returns_owned_closure(gen, val));
    TempSeq s;
    const char* lv = NULL;
    const char* lr = NULL;
    if (temp_val) {
        seq_open(gen, &s);
        lv = seq_let(gen, &s, "_AeClosure", "_ae_lv");
        generate_expression(gen, val);
        seq_next(gen, &s);
        lr = seq_let(gen, &s, e->wrapper ? "const char*" : "int", "_ae_lr");
    }
    fprintf(gen->output, "%s(", fn);
    for (int i = 0; i < e->val_idx; i++) {
        if (i) fprintf(gen->output, ", ");
        if (i == 1 && strcmp(e->owned, "map_put_closure_owned") == 0) {
            /* The key as it is, an AetherString with its length or a plain
             * char*: the map reads either shape (#2469). */
            fprintf(gen->output, "(const char*)(");
            generate_expression(gen, call->children[i]);
            fprintf(gen->output, ")");
        } else {
            generate_expression(gen, call->children[i]);
        }
    }
    fprintf(gen->output, ", (void*)_aether_box_closure(");
    if (temp_val) {
        /* A store whose result nobody reads (a statement) yields nothing:
         * a trailing value there is an unused expression to the C
         * compiler (clang -Wunused-value). */
        fprintf(gen->output, "%s))", lv);
        seq_next(gen, &s);
        fprintf(gen->output, "_aether_closure_env_release(%s.env)", lv);
        seq_next(gen, &s);
        fprintf(gen->output, discarded ? "(void)%s" : "%s", lr);
        seq_close(gen, &s);
    } else {
        generate_expression(gen, val);
        fprintf(gen->output, "))");
    }
}

/* The type of message `msg`'s field `name` when it is a fixed-size array,
 * which the message holds by value and owns the elements of; else NULL. */
static Type* msg_array_field(CodeGenerator* gen, const char* msg, const char* name) {
    Type* t = message_field_type(gen->program, msg, name);
    return type_is_sized_array(t) ? t : NULL;
}

int message_has_array_fields(CodeGenerator* gen, ASTNode* message) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (fi && fi->type == AST_FIELD_INIT && msg_array_field(gen, message->value, fi->value))
            return 1;
    }
    return 0;
}

/* #3847: does `v`, stored into message field `f`, box a closure
 * (emit_closure_into_ptr)? A bare function there is its code address. */
static int message_field_boxes(CodeGenerator* gen, MessageFieldDef* f, ASTNode* v) {
    return f && f->type_kind == TYPE_PTR && fn_value_into_ptr(gen, v) && !bare_top_level_fn(gen, v);
}

/* #3847: does message literal `message` box a closure into any field? Its
 * send carries the message whole, where the mark of each box is
 * (message_box_slot), never as a bare payload. */
static int message_literal_boxes(CodeGenerator* gen, ASTNode* message, MessageDef* msg_def) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (fi && fi->type == AST_FIELD_INIT && fi->child_count > 0 &&
            message_field_boxes(gen, find_msg_field(msg_def, fi->value), fi->children[0]))
            return 1;
    }
    return 0;
}

/* The initializers of message literal `message` after its `._message_id`.
 * A fixed-size array is left out: C initializes no array from an array
 * value, so emit_message_array_fills fills it once the message exists. */
void emit_message_field_inits(CodeGenerator* gen, ASTNode* message, MessageDef* msg_def,
                              int copy_strings) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (!fi || fi->type != AST_FIELD_INIT || msg_array_field(gen, message->value, fi->value))
            continue;
        fprintf(gen->output, ", .%s = ", fi->value);
        if (fi->child_count == 0) continue;
        /* A struct, an optional or a tuple that owns is taken as any place
         * of its type takes it; an optional's bare value is wrapped. */
        Type* ft = message_field_type(gen->program, message->value, fi->value);
        MessageFieldDef* fdef = find_msg_field(msg_def, fi->value);
        if (ft && ft->kind != TYPE_STRING && ft->kind != TYPE_FUNCTION && own_type_owns(gen, ft)) {
            emit_value_take(gen, fi->children[0], ft);
        } else if (ft && ft->kind == TYPE_OPTIONAL) {
            emit_optional_coerced(gen, fi->children[0], ft);
        } else if (copy_strings && fdef && fdef->type_kind == TYPE_STRING) {
            fprintf(gen->output, "_aether_msg_str(");
            emit_message_field_init(gen, fdef, fi->children[0]);
            fprintf(gen->output, ", %d)", message_string_init_owned(gen, fi->children[0]));
        } else if (emit_float_to_int(gen, fi->children[0], ft)) {
            /* #3524: a float into an integer field saturates. */
        } else {
            emit_message_field_init(gen, fdef, fi->children[0]);
        }
    }
    /* #3847: each box made above is marked where it was made, for the
     * message's release (message_box_slot). */
    ASTNode* def = find_message_definition(gen->program, message->value);
    int bytes = message_box_bytes(def);
    if (bytes <= 0 || !message_literal_boxes(gen, message, msg_def)) return;
    fprintf(gen->output, ", ._ae_boxed = {");
    for (int b = 0; b < bytes; b++) {
        unsigned mark = 0;
        for (int i = 0; i < message->child_count; i++) {
            ASTNode* fi = message->children[i];
            int slot = fi && fi->type == AST_FIELD_INIT && fi->child_count > 0 &&
                       message_field_boxes(gen, find_msg_field(msg_def, fi->value), fi->children[0])
                           ? message_box_slot(def, fi->value) : -1;
            if (slot >= 0 && slot / 8 == b) mark |= 1u << (slot % 8);
        }
        fprintf(gen->output, "%s0x%xu", b ? ", " : " ", mark);
    }
    fprintf(gen->output, " }");
}

/* Does message literal `message` share a field with its sender that
 * emit_message_publishes publishes? */
int message_needs_publish(CodeGenerator* gen, ASTNode* message) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        if (!fi || fi->type != AST_FIELD_INIT || !fi->value || fi->child_count == 0) continue;
        Type* ft = message_field_type(gen->program, message->value, fi->value);
        if (ft && ft->kind != TYPE_STRING && ft->kind != TYPE_FUNCTION && own_part_owns(gen, ft) &&
            own_publish_call(gen, ft, "x"))
            return 1;
    }
    return 0;
}

/* Each fixed-size array field of message literal `message` filled into the
 * message `lv`, each element taken: parts of the sequence `s`, or
 * statements when it is NULL. */
void emit_message_array_fills(CodeGenerator* gen, ASTNode* message, const char* lv, TempSeq* s) {
    for (int i = 0; i < message->child_count; i++) {
        ASTNode* fi = message->children[i];
        Type* t = fi && fi->type == AST_FIELD_INIT && fi->child_count > 0
                      ? msg_array_field(gen, message->value, fi->value) : NULL;
        if (!t) continue;
        if (s) seq_next(gen, s);
        emit_array_fill(gen, cg_internf("%s.%s", lv, fi->value), fi->children[0], t);
        if (!s) fprintf(gen->output, "; ");
    }
}

static int emit_counted_literal(CodeGenerator* gen, const ASTNode* e, ASTNode* lit, Type* elem);
static void emit_frame_literal(CodeGenerator* gen, ASTNode* lit, const char* ct, int n);
static void emit_kept_slice(CodeGenerator* gen, ASTNode* place, ASTNode* value, Type* st);
static void emit_slice_place(CodeGenerator* gen, ASTNode* a);

/* #4294: the array literal being stored whole into a place reached by no
 * index, and that place, whose buffer it may be written into. */
static const ASTNode* g_literal_store = NULL;
static ASTNode* g_literal_place = NULL;

/* The value of a message's field. An array literal in a slice field is the
 * checker's view of it, a buffer the message holds (emit_counted_literal). */
void emit_message_field_init(CodeGenerator* gen, MessageFieldDef* fdef, ASTNode* rhs) {
    /* Cons-cell context: when the target field is `*StringSeq` and the
     * RHS is an array literal, stamp the literal's node_type so the
     * AST_ARRAY_LITERAL codegen case takes the cons-chain branch
     * rather than the static-array one. Same disambiguation rule as
     * variable declarations — keeps the user-visible syntax consistent
     * across all literal-target contexts. See typechecker.c
     * (AST_VARIABLE_DECLARATION) and codegen_expr.c
     * (AST_ARRAY_LITERAL) for the matching code paths. */
    if (rhs && rhs->type == AST_ARRAY_LITERAL && fdef && fdef->c_type &&
        strcmp(fdef->c_type, "StringSeq*") == 0) {
        if (rhs->node_type) free_type(rhs->node_type);
        rhs->node_type = make_string_seq_ptr_type();
    }
    /* #2525: a closure field holds a reference of its own, released by
     * `_aether_msg_release_<Msg>` once the handler is done: a fresh closure's
     * is adopted, a local's or a field's retained. */
    if (rhs && rhs->node_type && rhs->node_type->kind == TYPE_FUNCTION &&
        !rhs->node_type->is_fnptr && fdef && fdef->c_type &&
        strcmp(fdef->c_type, "_AeClosure") == 0) {
        emit_closure_take(gen, rhs);
        return;
    }
    /* #2890: a `ptr` field takes a closure boxed, as a `ptr` parameter
     * does, and a bare function as its code address. */
    if (fdef && fdef->type_kind == TYPE_PTR && emit_closure_into_ptr(gen, rhs)) return;
    generate_expression(gen, rhs);
}

// Emit a send target expression with the correct C cast.
int ask_timeout_ms(ASTNode* ask) {
    if (ask && ask->child_count >= 3 && ask->children[2] && ask->children[2]->value)
        return atoi(ask->children[2]->value);
    return 5000;
}

// Actor refs produce (ActorBase*)(expr) directly.
// Int/int64 values (actor refs stored in int message fields or state) need
// (ActorBase*)(intptr_t)(expr) to avoid pointer-width conversion warnings.
// #3172: the target goes through _aether_send_target, which panics, by name
// and place, on a null reference (`op` is "send" or "ask"), as #3098's check
// does for a call through a null function pointer: the send read the null
// actor's fields and the process died of an access violation, past the
// barrier that catches an actor's panic.
/* The target `target` names, as a `void*`. */
static void emit_send_target_value(CodeGenerator* gen, ASTNode* target) {
    int needs_intptr = target->node_type &&
        (target->node_type->kind == TYPE_INT || target->node_type->kind == TYPE_INT64);
    fprintf(gen->output, "(void*)(");
    if (needs_intptr) fprintf(gen->output, "(intptr_t)");
    generate_expression(gen, target);
    fprintf(gen->output, ")");
}

/* The panic's reason for a send or an ask (`op`) to a null `target`. */
static void emit_send_target_why(CodeGenerator* gen, ASTNode* target, const char* op) {
    fprintf(gen->output, "\"null_actor_%s: %s to a null actor reference at \" ", op, op);
    emit_slice_diag_file(gen, target);
    fprintf(gen->output, " \":%d:%d\"", target->line, target->column);
}

/* The target a send or an ask (`op`) read into `var` (emit_send_target_value,
 * before the message takes any field, #3827), as the actor it sends to: a
 * null one panics here, by name and place (#3172). */
static void emit_send_target_read(CodeGenerator* gen, const char* var, ASTNode* target,
                                  const char* op) {
    fprintf(gen->output, "(ActorBase*)_aether_send_target(%s, ", var);
    emit_send_target_why(gen, target, op);
    fprintf(gen->output, ")");
}

/* What message `lv`, built from literal `message`, took for its fields,
 * given back when its target is null, before that panic (#3847): by the
 * message's release, as a dropped message's is and as the receiver's
 * handler end releases what the handler did not take. That release gives
 * back the fields the message owns and each box its send made in a `ptr`
 * field and marked (message_box_slot). A message with nothing to give back
 * has no release; one that boxed a closure is always sent whole, never as a
 * bare payload (message_literal_boxes). With `emit`, writes the release as
 * a void expression. Returns 1 when there is one. */
static int message_take_releases(CodeGenerator* gen, ASTNode* message, const char* lv, int emit) {
    if (!message_owns_fields(gen, message->value)) return 0;
    if (emit) fprintf(gen->output, "_aether_msg_release_%s(&%s)", message->value, lv);
    return 1;
}

/* The release of message_take_releases as a statement run when the target
 * read into `to` is null, or nothing when the message took nothing. */
static void emit_null_target_releases(CodeGenerator* gen, ASTNode* message, const char* lv,
                                      const char* to) {
    if (!message_take_releases(gen, message, lv, 0)) return;
    fprintf(gen->output, "if (!%s) (void)(", to);
    message_take_releases(gen, message, lv, 1);
    fprintf(gen->output, "); ");
}

/* Length of the valid UTF-8 sequence starting at `s`, or 1 if the
 * bytes do not form one (lone continuation byte, truncated sequence,
 * overlong-agnostic on purpose: structural validity is enough here).
 * Used by the string-literal emitter to keep human text readable in
 * generated C while byte-escaping everything that is not valid text. */
static int utf8_sequence_length(const char* s) {
    unsigned char c0 = (unsigned char)s[0];
    int len;
    if ((c0 & 0xE0) == 0xC0) len = 2;
    else if ((c0 & 0xF0) == 0xE0) len = 3;
    else if ((c0 & 0xF8) == 0xF0) len = 4;
    else return 1;
    for (int i = 1; i < len; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) return 1;
    }
    return len;
}

/* The bytes of `str` as the inside of a C string literal, every byte C
 * cannot carry raw escaped. With `printf_format` a '%' is doubled, for the
 * format string of an interpolation (printf / _aether_interp). The text of
 * an interpolation is the same decoded bytes as a plain literal's, so it is
 * spelled the same way here: it used to be read again as escapes, so an
 * escaped backslash before `0`, `n` or `x` became a NUL, a newline or a
 * byte (#2512). */
void emit_c_string_body(CodeGenerator* gen, const char* str, int printf_format) {
    emit_c_string_bytes(gen, str, strlen(str), printf_format);
}

/* As emit_c_string_body, for `len` bytes that may include a NUL (#2520). In
 * a printf format a NUL cannot be carried (it would end the format), so it
 * is written as `%c`, and the caller passes a 0 argument for each one
 * (emit_text_nul_args); in a C literal it is the octal `\000`. */
void emit_c_string_bytes(CodeGenerator* gen, const char* str, size_t len, int printf_format) {
    const char* end = str + len;
    while (str < end) {
        unsigned char ch = (unsigned char)*str;
        switch (*str) {
            case '\0': fprintf(gen->output, printf_format ? "%%c" : "\\000"); break;
            case '\n': fprintf(gen->output, "\\n"); break;
            case '\t': fprintf(gen->output, "\\t"); break;
            case '\r': fprintf(gen->output, "\\r"); break;
            case '\\': fprintf(gen->output, "\\\\"); break;
            case '"': fprintf(gen->output, "\\\""); break;
            case '%': fprintf(gen->output, printf_format ? "%%%%" : "%%"); break;
            default:
                if (ch < 0x20 || ch == 0x7F) {
                    /* Zero-padded OCTAL, never \x: a C hex escape has no
                     * length limit, so "\x01a" re-lexes as byte 0x1A
                     * (silent corruption when the next char is a hex
                     * digit). \001 is exactly three digits and cannot
                     * munch. */
                    fprintf(gen->output, "\\%03o", ch);
                } else if (ch >= 0x80) {
                    /* Bytes above ASCII: emit a VALID UTF-8 sequence raw so
                     * human text stays readable in the generated C; escape
                     * anything else (decoded \x binary, e.g. CBOR/MsgPack
                     * test vectors) so the output stays valid text and
                     * every downstream tool (grep/awk/editors) treats it
                     * uniformly on all platforms. */
                    int seq = utf8_sequence_length(str);
                    if (seq > 1) {
                        for (int b = 0; b < seq; b++) {
                            fprintf(gen->output, "%c", str[b]);
                        }
                        str += seq - 1;
                    } else {
                        fprintf(gen->output, "\\%03o", ch);
                    }
                } else {
                    fprintf(gen->output, "%c", *str);
                }
                break;
        }
        str++;
    }
}

/* Emit `s` as a C string literal: quoted, with every byte C cannot carry
 * raw escaped. The one spelling of an Aether string literal in the C, so a
 * literal reads the same wherever codegen writes one (an expression, a
 * function-clause pattern, a guard). */
void emit_c_string_literal(CodeGenerator* gen, const char* str) {
    fprintf(gen->output, "\"");
    emit_c_string_body(gen, str, 0);
    fprintf(gen->output, "\"");
}

/* #2520: the index of the static AetherString carrying `bytes`, registering
 * it on first sight. The registry is filled by the pre-pass of
 * emit_static_string_literals before any program text is emitted, so a use
 * always finds its entry; a literal first seen after that pass would name
 * an object the C compiler has not seen, which fails the build rather than
 * cutting the literal. */
/* #3890: the name of a literal's C objects, `_ae_slit_<name>`: the 64-bit
 * FNV-1a hash of its bytes in hex. A name taken from the entry's position
 * changed whenever a literal was added or removed before it, so one new
 * string renumbered every later one and the diff of the generated C between
 * two releases, or two targets, ran to thousands of lines for a one-line
 * change. Hashing the content keeps a literal's name for as long as its
 * bytes. Two literals with different bytes and the same hash (none is
 * expected) are told apart by a suffix, `_2`, `_3`, in the order they are
 * registered, so the names stay unique and still follow from the input. */
static char* static_string_literal_name(CodeGenerator* gen, const char* bytes, int len) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int i = 0; i < len; i++) {
        h ^= (unsigned char)bytes[i];
        h *= 0x100000001b3ULL;
    }
    char base[24];
    snprintf(base, sizeof base, "%016llx", (unsigned long long)h);
    int same = 0;
    for (int i = 0; i < gen->static_str_count; i++) {
        if (strncmp(gen->static_str_names[i], base, 16) == 0 &&
            (gen->static_str_names[i][16] == '\0' || gen->static_str_names[i][16] == '_')) same++;
    }
    char name[40];
    if (same == 0) snprintf(name, sizeof name, "%s", base);
    else snprintf(name, sizeof name, "%s_%d", base, same + 1);
    char* out = strdup(name);
    if (!out) {
        fprintf(stderr, "Fatal: out of memory registering a string literal\n");
        exit(1);
    }
    return out;
}

int static_string_literal_index(CodeGenerator* gen, const char* bytes, int len) {
    for (int i = 0; i < gen->static_str_count; i++) {
        if (gen->static_str_lens[i] == len &&
            memcmp(gen->static_str_bytes[i], bytes, (size_t)len) == 0) return i;
    }
    if (gen->static_str_count >= gen->static_str_capacity) {
        gen->static_str_capacity = gen->static_str_capacity ? gen->static_str_capacity * 2 : 8;
        gen->static_str_bytes = aether_xrealloc(gen->static_str_bytes,
                                                gen->static_str_capacity * sizeof(char*));
        gen->static_str_lens = aether_xrealloc(gen->static_str_lens,
                                               gen->static_str_capacity * sizeof(int));
        gen->static_str_used = aether_xrealloc(gen->static_str_used,
                                               (size_t)gen->static_str_capacity);
        gen->static_str_names = aether_xrealloc(gen->static_str_names,
                                                gen->static_str_capacity * sizeof(char*));
    }
    char* copy = malloc((size_t)len + 1);
    if (!copy) {
        fprintf(stderr, "Fatal: out of memory registering a string literal\n");
        exit(1);
    }
    memcpy(copy, bytes, (size_t)len);
    copy[len] = '\0';
    gen->static_str_bytes[gen->static_str_count] = copy;
    gen->static_str_lens[gen->static_str_count] = len;
    gen->static_str_used[gen->static_str_count] = 0;
    gen->static_str_names[gen->static_str_count] = static_string_literal_name(gen, bytes, len);
    return gen->static_str_count++;
}

static void collect_static_string_literals(CodeGenerator* gen, ASTNode* node) {
    if (!node) return;
    if (node->value &&
        (node->type == AST_LITERAL || node->type == AST_PATTERN_LITERAL) &&
        node->node_type && node->node_type->kind == TYPE_STRING) {
        static_string_literal_index(gen, node->value, ast_literal_length(node));
    }
    for (int i = 0; i < node->child_count; i++) {
        collect_static_string_literals(gen, node->children[i]);
    }
}

#define AE_SLIT_USED_STRING 1   /* `&_ae_slit_<name>`, the pinned string */
#define AE_SLIT_USED_BYTES  2   /* `_ae_slit_<name>_bytes` only */

/* The static string of literal `i`, and its bytes, in the layout of
 * std/string/aether_string.h; the pinned string only when `with_string`. */
static void emit_static_string_literal(CodeGenerator* gen, int i, int with_string) {
    int len = gen->static_str_lens[i];
    const char* name = gen->static_str_names[i];
    fprintf(gen->output, "static const char _ae_slit_%s_bytes[] = \"", name);
    emit_c_string_bytes(gen, gen->static_str_bytes[i], (size_t)len, 0);
    fprintf(gen->output, "\";\n");
    if (!with_string) return;
    fprintf(gen->output, "static const _AeStaticStr _ae_slit_%s = { 0x%Xu, 0x%X, %d, %d, (char*)_ae_slit_%s_bytes };\n",
            name, (unsigned)AETHER_STRING_MAGIC, (unsigned)AETHER_STRING_PINNED_REFS,
            len, len + 1, name);
}

/* The heading and the struct type the literals are written with. */
static void emit_static_string_literals_head(CodeGenerator* gen) {
    fprintf(gen->output, "/* The program's string literals: static, pinned AetherStrings. */\n");
    /* The runtime declares AetherString from the same field list, so the
     * layout written here is the layout the string functions read. */
#define AE_STR_ABI_TEXT_(...) #__VA_ARGS__
#define AE_STR_ABI_TEXT(...) AE_STR_ABI_TEXT_(__VA_ARGS__)
    fprintf(gen->output, "typedef struct { %s } _AeStaticStr;\n",
            AE_STR_ABI_TEXT(AETHER_STRING_FIELDS));
#undef AE_STR_ABI_TEXT
#undef AE_STR_ABI_TEXT_
}

/* R1 of the ownership model: every string literal of the program is a
 * counted string like any other, so `release` is right on any string value.
 * Each distinct literal is emitted once, as a static AetherString with its
 * length, in the layout of std/string/aether_string.h, pinned
 * (AETHER_STRING_PINNED_REFS) so that string_retain and string_release leave
 * it alone and it is never freed. Its bytes keep every NUL (#2520), since the
 * length, not a terminator, says where it ends. Where a literal goes to C as
 * characters (an extern's argument, a C struct's field, println's puts), it
 * is written as those characters instead (emit_string_literal_chars).
 *
 * So a literal may be registered here and never named by the C: `println("x")`
 * is `puts("x")`. Its static would be an unused `static const`, which
 * -Wunused-const-variable (in -Wall, for C, on gcc and clang) reports and
 * -Werror fails the build on. The definitions are therefore written once the
 * program is, at the offset noted here, for the literals the C names
 * (emit_used_static_string_literals). An output that cannot be read back and
 * rewritten (a write-only device) gets every one here, as before. */
void emit_static_string_literals(CodeGenerator* gen, ASTNode* program) {
    collect_static_string_literals(gen, program);
    if (gen->static_str_count == 0) return;
    if (codegen_output_rewritable(gen) && fflush(gen->output) == 0) {
        gen->static_str_pos = ftell(gen->output);
        if (gen->static_str_pos >= 0) return;
    }
    gen->static_str_pos = -1;
    emit_static_string_literals_head(gen);
    for (int i = 0; i < gen->static_str_count; i++) {
        emit_static_string_literal(gen, i, 1);
    }
}

/* The definitions of the literals the C names, where
 * emit_static_string_literals left room for them: the file from there is
 * written again after them. Called once everything else is written. */
void emit_used_static_string_literals(CodeGenerator* gen) {
    long pos = gen->static_str_pos;
    if (pos < 0) return;
    gen->static_str_pos = -1;
    int any = 0;
    for (int i = 0; i < gen->static_str_count; i++) {
        if (gen->static_str_used[i]) { any = 1; break; }
    }
    if (!any) return;
    FILE* out = gen->output;
    if (fflush(out) != 0) goto fail;
    long end = ftell(out);
    if (end < pos) goto fail;
    size_t n = (size_t)(end - pos);
    char* tail = (char*)aether_xrealloc(NULL, n ? n : 1);
    if (fseek(out, pos, SEEK_SET) != 0 || fread(tail, 1, n, out) != n ||
        fseek(out, pos, SEEK_SET) != 0) {
        free(tail);
        goto fail;
    }
    emit_static_string_literals_head(gen);
    for (int i = 0; i < gen->static_str_count; i++) {
        unsigned char used = gen->static_str_used[i];
        if (used) emit_static_string_literal(gen, i, (used & AE_SLIT_USED_STRING) != 0);
    }
    fwrite(tail, 1, n, out);
    fflush(out);
    free(tail);
    return;
fail:
    fprintf(stderr, "Fatal: the program's string literals could not be written\n");
    exit(1);
}

void emit_string_literal_node(CodeGenerator* gen, const ASTNode* lit) {
    int idx = static_string_literal_index(gen, lit->value, ast_literal_length(lit));
    gen->static_str_used[idx] |= AE_SLIT_USED_STRING;
    fprintf(gen->output, "((const char*)&_ae_slit_%s)", gen->static_str_names[idx]);
}

void emit_string_literal_chars(CodeGenerator* gen, const ASTNode* lit) {
    if (lit->value_len > 0) {
        /* Its bytes, a NUL included, as the pinned string holds them, typed
         * `char*` as a C string literal is (#3039): the static array is
         * `const`, and passing it where C takes a `void*` (an extern's
         * `ptr`) discarded the qualifier, a -Werror failure. The storage
         * stays read-only, as a C literal's is, and the pinned string
         * (`_ae_slit_<name>`) is untouched (R1). */
        int idx = static_string_literal_index(gen, lit->value, lit->value_len);
        gen->static_str_used[idx] |= AE_SLIT_USED_BYTES;
        fprintf(gen->output, "((char*)_ae_slit_%s_bytes)", gen->static_str_names[idx]);
    } else {
        emit_c_string_literal(gen, lit->value);
    }
}

/* A string value as the characters C reads (R4): a literal as its C
 * literal, anything else, a counted or pinned string, through
 * aether_string_data, which also passes a plain C string as it is. */
void emit_string_as_c_chars(CodeGenerator* gen, ASTNode* e) {
    if (e && e->type == AST_LITERAL) {
        emit_string_literal_chars(gen, e);
        return;
    }
    fprintf(gen->output, "aether_string_data(");
    generate_expression(gen, e);
    fprintf(gen->output, ")");
}

/* An argument of a builtin the runtime implements in C: a string as its
 * characters (R4), anything else as it is. */
static void emit_c_builtin_arg(CodeGenerator* gen, ASTNode* e) {
    if (e && e->node_type && e->node_type->kind == TYPE_STRING) emit_string_as_c_chars(gen, e);
    else generate_expression(gen, e);
}

void emit_print_literal_format(CodeGenerator* gen, const ASTNode* lit) {
    /* A print with only a literal format has no conversions (the type
     * checker refuses one without an argument), so its text is known here:
     * `%%` is a percent sign and every other byte, a NUL included (#2520),
     * is written as is, with no printf at run time. */
    int len = ast_literal_length(lit);
    char* text = (char*)malloc((size_t)len + 1);
    if (!text) {
        fprintf(stderr, "Fatal: out of memory decoding a print format\n");
        exit(1);
    }
    int n = 0;
    for (int i = 0; i < len; i++) {
        text[n++] = lit->value[i];
        if (lit->value[i] == '%' && i + 1 < len && lit->value[i + 1] == '%') i++;
    }
    fprintf(gen->output, "aether_write_bytes(stdout, \"");
    emit_c_string_bytes(gen, text, (size_t)n, 0);
    fprintf(gen->output, "\", %d, 0)", n);
    free(text);
}

void emit_string_literal_write(CodeGenerator* gen, const ASTNode* lit, int newline) {
    fprintf(gen->output, "aether_write_bytes(stdout, \"");
    emit_c_string_bytes(gen, lit->value, (size_t)lit->value_len, 0);
    fprintf(gen->output, "\", %d, %d)", lit->value_len, newline ? 1 : 0);
}

/* #2520: the `0` argument for each `%c` that emit_c_string_bytes wrote for
 * a NUL of an interpolation's text segment. */
static void emit_text_nul_args(CodeGenerator* gen, const ASTNode* text) {
    for (int i = 0; i < text->value_len; i++) {
        if (text->value[i] == '\0') fprintf(gen->output, ", 0");
    }
}

/* True when `n` spells the null pointer in a comparison: the `null` keyword,
 * the identifier `NULL`, or a bare literal `0`, but NOT the one-character
 * string literal `"0"`. Both literals carry the text `0` in `value`; only the
 * string one is TYPE_STRING at parse time (create_literal_node), so
 * that is what tells them apart. Pre-#2206 `s != "0"` was taken for a
 * null check and emitted a bare pointer compare against a `.rodata`
 * literal, which was never equal (and drew clang's -Wstring-compare). */
static int is_null_compare_operand(const ASTNode* n) {
    if (!n) return 0;
    /* #3129: the `null` keyword. `s == null` asks whether there is a string
     * at all, a pointer test; it went to string_equals, which happened to
     * answer it only while a null string compared unequal to everything. */
    if (n->type == AST_NULL_LITERAL) return 1;
    if (!n->value) return 0;
    if (n->type == AST_IDENTIFIER) return strcmp(n->value, "NULL") == 0;
    if (n->type != AST_LITERAL) return 0;
    if (n->node_type && n->node_type->kind == TYPE_STRING) return 0;
    return strcmp(n->value, "0") == 0;
}

/* 1 when the binary expression `expr` compares two strings: ==, !=, <, >,
 * <= or >= with both sides strings, or one a string and the other a `ptr`
 * that may carry an AetherString (string.from_int, fs.read_binary, ...;
 * #267), and neither side a null literal (that is a null check). Shared by
 * every place a binary expression is emitted, so a comparison means the
 * same thing in a function-clause guard as anywhere else (#2515). */
int binary_is_string_compare(const ASTNode* expr) {
    if (!expr || !expr->value || expr->child_count < 2) return 0;
    const char* op = expr->value;
    if (strcmp(op, "==") != 0 && strcmp(op, "!=") != 0 && strcmp(op, "<") != 0 &&
        strcmp(op, ">") != 0 && strcmp(op, "<=") != 0 && strcmp(op, ">=") != 0) return 0;
    const ASTNode* l = expr->children[0];
    const ASTNode* r = expr->children[1];
    if (is_null_compare_operand(l) || is_null_compare_operand(r)) return 0;
    Type* lt = l ? l->node_type : NULL;
    Type* rt = r ? r->node_type : NULL;
    int ls = lt && lt->kind == TYPE_STRING, rs = rt && rt->kind == TYPE_STRING;
    int lp = lt && lt->kind == TYPE_PTR,    rp = rt && rt->kind == TYPE_PTR;
    return (ls && rs) || (ls && rp) || (lp && rs);
}

/* The two halves around the operands of a string comparison `a OP b`. A
 * string carries its length, so it compares by length and bytes through
 * string_equals / string_compare, which read either string shape: strcmp
 * stopped at the first NUL, so "x\0y" == "x" was true (#2515). Both keep a
 * one-pass strcmp for two plain C strings. */
void emit_string_compare_open(CodeGenerator* gen, const char* op) {
    if (strcmp(op, "==") == 0)      fprintf(gen->output, "string_equals(");
    else if (strcmp(op, "!=") == 0) fprintf(gen->output, "!string_equals(");
    else                            fprintf(gen->output, "(string_compare(");
}

void emit_string_compare_close(CodeGenerator* gen, const char* op) {
    if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) fprintf(gen->output, ")");
    else fprintf(gen->output, ") %s 0)", get_c_operator(op));
}

/* ---- #1286 first-class slices ------------------------------------------ */

static const char* slice_elem_c_type(const Type* t) {
    return (t && t->kind == TYPE_ARRAY && t->element_type)
           ? get_c_type(t->element_type) : "char";
}

/* --bce-lines records each lowering, then folds copies of the same
 * source operation (notably the general and unbounded-view bodies). */
enum BoundsDecision {
    BOUNDS_ELIDED = 1,
    BOUNDS_VIEW = 2,
    BOUNDS_RAW = 4,
    BOUNDS_KEPT = 8,
    BOUNDS_RAW_RANGE = 16
};

typedef struct BoundsSite {
    const ASTNode* owner;
    const char* file;
    const char* origin;
    int line, column;
    const char* kind;
    unsigned decisions;
} BoundsSite;

static void record_bounds(CodeGenerator* gen, ASTNode* expr, const char* kind,
                          enum BoundsDecision decision) {
    BoundsReport* report = gen->bounds_report;
    if (!report) return;
    if (report->count == report->capacity) {
        report->capacity = report->capacity ? report->capacity * 2 : 64;
        report->sites = aether_xrealloc(report->sites, report->capacity * sizeof(BoundsSite));
    }
    const char* path = expr->source_file ? expr->source_file : gen->source_file;
    BoundsSite* site = &report->sites[report->count++];
    /* A temporary AST may disappear before the report is printed. */
    site->owner = gen->current_function;
    site->origin = cg_internf("%s", path ? path : "?");
    site->file = codegen_output_path(site->origin);
    site->line = expr->line;
    site->column = expr->column;
    site->kind = kind;
    site->decisions = decision;
}

static int compare_bounds_sites(const void* left, const void* right) {
    const BoundsSite* a = left;
    const BoundsSite* b = right;
    int order = strcmp(a->file, b->file);
    if (order) return order;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    if (a->column != b->column) return a->column < b->column ? -1 : 1;
    order = strcmp(a->kind, b->kind);
    return order ? order : strcmp(a->origin, b->origin);
}

static const char* bounds_reason(const BoundsSite* site) {
    if (site->decisions & BOUNDS_RAW_RANGE)
        return "numeric range checked, source extent unknown";
    if (site->decisions & BOUNDS_KEPT) {
        if (site->decisions & BOUNDS_VIEW)
            return "general body keeps a check, unbounded-view body has no bound";
        if (strcmp(site->kind, "slice range") == 0) return "range not proven";
        return "index range not proven";
    }
    if (site->decisions & BOUNDS_RAW) return "unbounded view, sentinel test emitted";
    if (site->decisions & BOUNDS_VIEW) return "unbounded view";
    return NULL;
}

static int checkfree_root(ASTNode* fn) {
    return fn && (fn->type == AST_FUNCTION_DEFINITION || fn->type == AST_BUILDER_FUNCTION) &&
           annotation_has_marker(fn->annotation, "checkfree");
}

int codegen_has_checkfree(ASTNode* program) {
    for (int i = 0; i < program->child_count; i++)
        if (checkfree_root(program->children[i])) return 1;
    return 0;
}

/* Breadth-first, in source order. Each body has one shortest path from
 * this root, even across recursive calls and multiple dispatch clauses. */
typedef struct {
    ASTNode* program;
    ASTNode* root;
    const char* input;
    int no_contracts;
    StrMap paths;
    ASTNode** queue;
    size_t count, capacity;
} CheckfreeWalk;

static const char* body_key(const ASTNode* fn) {
    return cg_internf("%p", (const void*)fn);
}

static void checkfree_enqueue(CheckfreeWalk* w, ASTNode* fn, const char* path) {
    if (strmap_has(&w->paths, body_key(fn))) return;
    const DefClauses* clauses = fn_def_clause_set(w->program, fn);
    for (int i = 0; i < (clauses ? clauses->count : 1); i++) {
        ASTNode* body = clauses ? clauses->nodes[i] : fn;
        strmap_put(&w->paths, body_key(body), (void*)path);
        if (w->count == w->capacity) {
            w->capacity = w->capacity ? 2 * w->capacity : 16;
            w->queue = aether_xrealloc(w->queue, w->capacity * sizeof(*w->queue));
        }
        w->queue[w->count++] = body;
    }
}

static void checkfree_error(CheckfreeWalk* w, const char* path, const char* file,
                            int line, int col, const char* reason) {
    const char *old_file, *old_source;
    aether_error_get_source(&old_file, &old_source);
    if (!file) file = w->input;
    aether_error_set_source(file, old_file && !strcmp(old_file, file) ? old_source : NULL);
    const char* root_file = w->root->source_file ? w->root->source_file : w->input;
    const char* mark = strstr(w->root->annotation, "checkfree;line=");
    int at = mark ? atoi(mark + strlen("checkfree;line=")) : w->root->line;
    aether_error_full(cg_internf("@checkfree: %s", reason), line, col,
                      "use --bce-lines to inspect bounds checks in this compilation",
                      cg_internf("@checkfree on %s:%d, call chain: %s",
                                 codegen_output_path(root_file), at, path),
                      AETHER_ERR_INVALID_OPERAND);
    aether_error_set_source(old_file, old_source);
}

/* Follow a local closure only when it has a single direct binding and
 * every use of the name is a call. Reject shadowing, mutation and escape. */
static int closure_name_stable(ASTNode* n, ASTNode* decl, const char* name) {
    if (!n) return 1;
    if (n != decl && n->value && !strcmp(n->value, name)) return 0;
    int first = n->type == AST_FUNCTION_CALL && n->value && !strcmp(n->value, "call") &&
                n->child_count && n->children[0] && n->children[0]->type == AST_IDENTIFIER;
    for (int i = first; i < n->child_count; i++)
        if (!closure_name_stable(n->children[i], decl, name)) return 0;
    return 1;
}

static ASTNode* checkfree_closure(ASTNode* fn, ASTNode* call) {
    if (!call->child_count || !call->children[0]) return NULL;
    ASTNode* arg = call->children[0];
    if (arg->type == AST_CLOSURE) return arg;
    if (arg->type != AST_IDENTIFIER || !arg->value) return NULL;
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode* block = fn->children[i];
        if (!block || block->type != AST_BLOCK) continue;
        for (int j = 0; j < block->child_count; j++) {
            ASTNode* d = block->children[j];
            if (d && d->type == AST_VARIABLE_DECLARATION && d->value &&
                !strcmp(d->value, arg->value) && d->child_count == 1 &&
                d->children[0] && d->children[0]->type == AST_CLOSURE &&
                closure_name_stable(fn, d, d->value))
                return d->children[0];
        }
    }
    return NULL;
}

static void checkfree_calls(CheckfreeWalk* w, ASTNode* fn, ASTNode* n, const char* path) {
    if (!n || (n != fn && n->type == AST_CLOSURE)) return;
    if (w->no_contracts && (n->type == AST_REQUIRES_CLAUSE || n->type == AST_ENSURES_CLAUSE))
        return;
    /* The slice ownership pass's intrinsics (`__slice_copy`, `__slice_drop`,
     * ...) take and give back references; none indexes, and their operands
     * are walked below. */
    if (n->type == AST_FUNCTION_CALL && n->value && !strncmp(n->value, "__slice_", 8)) {
        for (int i = 0; i < n->child_count; i++) checkfree_calls(w, fn, n->children[i], path);
        return;
    }
    if (n->type == AST_FUNCTION_CALL) {
        const char* name = n->value ? n->value : "<indirect>";
        ASTNode* target = !strcmp(name, "call") ? checkfree_closure(fn, n)
                                                : typecheck_direct_callee(w->program, fn, n);
        if (target) {
            const char* label = target->type == AST_CLOSURE ?
                cg_internf("closure at line %d", target->line) : target->value;
            checkfree_enqueue(w, target, cg_internf("%s -> %s", path, label));
        } else {
            checkfree_error(w, path, n->source_file, n->line, n->column,
                            cg_internf("cannot verify call to '%s' without a known Aether body", name));
        }
    }
    for (int i = 0; i < n->child_count; i++)
        checkfree_calls(w, fn, n->children[i], path);
}

void codegen_verify_checkfree(ASTNode* program, BoundsReport* report, const char* input,
                              int no_contracts) {
    if (report->count)
        qsort(report->sites, report->count, sizeof(BoundsSite), compare_bounds_sites);
    StrMap roots;
    strmap_init(&roots);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* root = program->children[i];
        if (!checkfree_root(root) || strmap_has(&roots, root->value)) continue;
        strmap_put(&roots, root->value, NULL);
        CheckfreeWalk w = {.program = program, .root = root, .input = input,
                           .no_contracts = no_contracts};
        strmap_init(&w.paths);
        checkfree_enqueue(&w, root, root->value);
        for (size_t j = 0; j < w.count; j++) {
            ASTNode* fn = w.queue[j];
            checkfree_calls(&w, fn, fn, strmap_get(&w.paths, body_key(fn)));
        }
        /* Combine only copies reachable from this root. A closure made
         * here but never invoked has its own owner and no call edge. */
        for (size_t j = 0; j < report->count; ) {
            BoundsSite site = report->sites[j];
            site.decisions = 0;
            const char* path = NULL;
            do {
                BoundsSite* copy = &report->sites[j++];
                const char* via = strmap_get(&w.paths, body_key(copy->owner));
                if (via && copy->decisions != BOUNDS_ELIDED) {
                    path = via;
                    site.decisions |= copy->decisions;
                }
            } while (j < report->count && !compare_bounds_sites(&site, &report->sites[j]));
            if (path)
                checkfree_error(&w, path, site.origin, site.line, site.column,
                                cg_internf("%s: %s", site.kind, bounds_reason(&site)));
        }
        free(w.queue);
        strmap_free(&w.paths);
    }
    strmap_free(&roots);
}

void codegen_print_bounds(BoundsReport* report, FILE* out) {
    BoundsSite* sites = report->sites;
    if (report->count) qsort(sites, report->count, sizeof(*sites), compare_bounds_sites);
    size_t unique = 0;
    for (size_t i = 0; i < report->count; i++) {
        if (unique && compare_bounds_sites(&sites[unique - 1], &sites[i]) == 0)
            sites[unique - 1].decisions |= sites[i].decisions;
        else
            sites[unique++] = sites[i];
    }
    size_t kept = 0, elided = 0, unchecked = 0;
    for (size_t i = 0; i < unique; ) {
        size_t start = i;
        size_t line_kept = 0, line_elided = 0, line_unchecked = 0;
        do {
            unsigned decisions = sites[i++].decisions;
            if (decisions & (BOUNDS_KEPT | BOUNDS_RAW_RANGE)) line_kept++;
            else if (decisions & (BOUNDS_VIEW | BOUNDS_RAW)) line_unchecked++;
            else line_elided++;
        } while (i < unique && sites[i].line == sites[start].line &&
                 strcmp(sites[i].file, sites[start].file) == 0);
        fprintf(out, "%s:%d  kept=%zu elided=%zu unchecked=%zu\n",
                sites[start].file, sites[start].line, line_kept, line_elided, line_unchecked);
        for (size_t j = start; j < i; j++) {
            const char* reason = bounds_reason(&sites[j]);
            if (reason) fprintf(out, "  col %d  %s  %s\n", sites[j].column, sites[j].kind, reason);
        }
        kept += line_kept;
        elided += line_elided;
        unchecked += line_unchecked;
    }
    fprintf(out, "bce: kept=%zu elided=%zu unchecked=%zu\n", kept, elided, unchecked);
}

/* The source path a bounds-check failure names, as a C string literal
 * (#2305), and the one a call through the empty closure names (#3091).
 * A path is written into generated C, so it is escaped like any string: a
 * Windows path's backslashes were emitted raw, and each `\G`, `\s`, `\d`
 * became an unknown-escape warning per access (a `\a` a BEL in the
 * message). Control characters are written as octal escapes. */
/* #3113: is `idx` an integer literal in `0 ..< n`? Such an index into a
 * `T[N]` needs no run-time test (the checker refuses one outside it). */
static int index_literal_within(const ASTNode* idx, int n) {
    if (!idx || idx->type != AST_LITERAL || !idx->value || !idx->node_type) return 0;
    TypeKind k = idx->node_type->kind;
    if (k != TYPE_INT && k != TYPE_INT64) return 0;
    int64_t v = 0;
    return contract_eval_int64((ASTNode*)idx, NULL, &v) && v >= 0 && v < n;
}

static void emit_slice_diag_file(CodeGenerator* gen, const ASTNode* n) {
    const char* path = (n && n->source_file) ? codegen_output_path(n->source_file) : "?";
    fputc('"', gen->output);
    for (const unsigned char* c = (const unsigned char*)path; *c; c++) {
        if (*c == '\\' || *c == '"') {
            fputc('\\', gen->output);
            fputc(*c, gen->output);
        } else if (*c < 0x20 || *c == 0x7f) {
            fprintf(gen->output, "\\%03o", *c);
        } else {
            fputc(*c, gen->output);
        }
    }
    fputc('"', gen->output);
}

/* #3064: is `bt` a uint32 or a uint64 branch of a value whose type `vt` is
 * signed (an int beside a uint32 joins to a long)? C's `?:` would make the
 * pair unsigned. */
static int signed_join_of_unsigned(Type* vt, Type* bt) {
    return vt && bt && !vt->distinct_name && (vt->kind == TYPE_INT || vt->kind == TYPE_INT64) &&
           (bt->kind == TYPE_UINT32 || bt->kind == TYPE_UINT64);
}

/* `e` as a value that is read, whatever it is part of. An index, and a
 * call (its arguments and its result), inside a store target are read:
 * `out[v[0] as int] = 1` and `at(p, v[0] as int).x = 1` store into `out`
 * and `*at(...)`, and read `v`. Generated as part of the target, a read of
 * a read-only view there went through aether_slice_at_w and panicked as a
 * write (#3025 review). */
static void generate_read(CodeGenerator* gen, ASTNode* e) {
    int saved = gen->generating_lvalue;
    gen->generating_lvalue = 0;
    generate_expression(gen, e);
    gen->generating_lvalue = saved;
}

/* Does `e` name a local that is an integer to the checker and a floating
 * value in C? A local first bound inside a branch or loop body is one C
 * variable of the type all its bindings join to, so where another body
 * binds it to a float it is a double here too, while this body's reads have
 * the type of this body's binding. Every such read converts to that type:
 * as the double it was, `b / 2` under `b = 7` was 3.5 where it was stored
 * and 3 where it was printed (#4252), and an index, `%`, `&` or a `switch`
 * did not compile (#4248). */
int reads_float_held(CodeGenerator* gen, const ASTNode* e) {
    if (!e || e->type != AST_IDENTIFIER || !e->value || !e->node_type) return 0;
    switch (e->node_type->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32:
        case TYPE_UINT16: case TYPE_UINT8: case TYPE_BYTE: break;
        default: return 0;
    }
    Type* t = declared_var_type(gen, e->value);
    return t && (t->kind == TYPE_FLOAT || t->kind == TYPE_FLOAT32 ||
                 t->kind == TYPE_LONGDOUBLE);
}

/* The operand of the unary `expr`. `++` and `--` store into it, so an
 * element of a slice there is a store target (#3025: aether_slice_at_w,
 * which refuses a read-only view), as `s[i] = v`'s is. */
static void generate_step_operand(CodeGenerator* gen, ASTNode* expr) {
    ASTNode* t = expr->children[0];
    int step = expr->value && (!strcmp(expr->value, "++") || !strcmp(expr->value, "--"));
    int store = step && t && t->type == AST_ARRAY_ACCESS && t->child_count > 0 &&
                t->children[0] && type_is_slice(t->children[0]->node_type);
    int saved = gen->generating_lvalue;
    /* Fixed arrays have the same lowering for reads and writes. Track
     * the operand for the report without changing lvalue generation. */
    BoundsReport* report = gen->bounds_report;
    const ASTNode* previous = report ? report->step_target : NULL;
    if (report && step) report->step_target = t;
    int place = (step || (expr->value && !strcmp(expr->value, "&"))) && reads_float_held(gen, t);
    if (store || place) gen->generating_lvalue = 1;
    generate_expression(gen, t);
    if (report) report->step_target = previous;
    gen->generating_lvalue = saved;
}

void generate_expression_as_elem_ptr(CodeGenerator* gen, ASTNode* expr) {
    if (expr && type_is_slice(expr->node_type)) {
        fprintf(gen->output, "((%s*)(", slice_elem_c_type(expr->node_type));
        generate_expression(gen, expr);
        fprintf(gen->output, ").ptr)");
        return;
    }
    generate_expression(gen, expr);
}

/* #2723: an argument for a fixed-size array parameter (`a: int[4]`). Such a
 * parameter is a value: the callee copies its caller's elements into an
 * array of its own (#2516), through a plain `E _param_a[N]`. An array a
 * `try` body writes has volatile elements (#2690), and passed as it stands
 * it discarded the qualifier (an error under -Werror). The storage may be
 * volatile when the array's root variable (`xs`, or `b` of `b.v`) is
 * written in a `try` body of this function, whatever the depth: such an
 * argument is copied into an array of the call's own, a compound literal
 * that lives as long as the call's block, read byte by byte through a
 * volatile pointer (_aether_array_arg_copy). Any other argument passes
 * as before, since copying it again would only cost. */
static int sized_array_arg_may_be_volatile(CodeGenerator* gen, ASTNode* arg) {
    if (!arg || !type_is_sized_array(arg->node_type) || arg->node_type->array_size <= 0)
        return 0;
    for (ASTNode* e = arg; e; ) {
        if (e->type == AST_IDENTIFIER) return e->value && is_try_clobbered_var(gen, e->value);
        if ((e->type == AST_MEMBER_ACCESS || e->type == AST_ARRAY_ACCESS) && e->child_count > 0) {
            e = e->children[0];
            continue;
        }
        return 0;
    }
    return 0;
}

void generate_sized_array_argument(CodeGenerator* gen, ASTNode* arg, Type* param_type) {
    if (!is_sized_array_param(param_type) || !sized_array_arg_may_be_volatile(gen, arg)) {
        generate_expression(gen, arg);
        return;
    }
    const char* et = get_c_type(param_type->element_type);
    /* (void*): cl.exe reads a `const char*` element's `const` as the
     * array's (C4090, #2799). */
    fprintf(gen->output, "((%s*)_aether_array_arg_copy((void*)(%s[%d]){0}, ", et, et,
            param_type->array_size);
    generate_expression(gen, arg);
    fprintf(gen->output, ", sizeof(%s[%d])))", et, param_type->array_size);
}

int is_empty_slice_value(const ASTNode* e) {
    if (!e || e->type != AST_SLICE_FROM_ARRAY || e->child_count < 1 || !e->children[0])
        return 0;
    const ASTNode* src = e->children[0];
    return src->type == AST_NULL_LITERAL ||
           (src->type == AST_ARRAY_LITERAL && src->child_count == 0);
}

void generate_expression_as_slice(CodeGenerator* gen, ASTNode* expr) {
    /* `[][..]`: no elements to hold, so the empty slice over no storage, as
     * `[]` given to a slice is (is_empty_slice_value). */
    if (expr && expr->type == AST_ARRAY_LITERAL && expr->child_count == 0) {
        fprintf(gen->output, "aether_slice_make((void*)0, 0)");
        return;
    }
    if (expr && type_is_sized_array(expr->node_type) && expr->node_type->array_size > 0) {
        if (emit_counted_literal(gen, NULL, expr, expr->node_type->element_type)) return;
        fprintf(gen->output, "%s(void*)(", slice_over_storage(gen, expr));
        /* An array literal is a brace list, which C takes only as an
         * initializer: give it storage, as AST_SLICE_FROM_ARRAY does.
         * `total([1, 2][..])` emitted `(void*)({1, 2})`, which gcc
         * rejects. */
        if (expr->type == AST_ARRAY_LITERAL && expr->node_type->element_type)
            emit_frame_literal(gen, expr, get_c_type(expr->node_type->element_type),
                               expr->node_type->array_size);
        else
            generate_expression(gen, expr);
        fprintf(gen->output, "), %d))", expr->node_type->array_size);
        return;
    }
    generate_expression(gen, expr);
}

/* The struct definition a member access reads from, when its base is a
 * struct value or a `*Struct` pointer; NULL otherwise. */
static ASTNode* member_base_struct_def(CodeGenerator* gen, const ASTNode* macc) {
    if (!gen || !gen->program || !macc || macc->child_count < 1) return NULL;
    const Type* bt = macc->children[0] ? macc->children[0]->node_type : NULL;
    if (!bt) return NULL;
    const char* sname = NULL;
    if (bt->kind == TYPE_STRUCT) sname = bt->struct_name;
    else if (bt->kind == TYPE_PTR && bt->element_type &&
             bt->element_type->kind == TYPE_STRUCT) sname = bt->element_type->struct_name;
    if (!sname) return NULL;
    return find_struct_definition_by_name(gen->program, sname);
}

static int struct_def_is_extern(const ASTNode* sdef) {
    return sdef && sdef->annotation && strncmp(sdef->annotation, "extern", 6) == 0;
}

/* Does the C value of `expr` arrive as a bare `T*` although its Aether
 * type is a `T[]` slice? True for a call into an extern C function
 * declared `-> T[]`, and for a read of an `extern struct`'s `T[]` field.
 * Such a value is wrapped into an unbounded slice view. */
int expr_is_c_view_of_slice(CodeGenerator* gen, const ASTNode* expr) {
    if (!expr || !type_is_slice(expr->node_type)) return 0;
    if (expr->type == AST_FUNCTION_CALL && expr->value) {
        const char* name = expr->value;
        if (gen->program && find_function_definition_by_name(gen->program, name)) return 0;
        Type* rt = lookup_extern_return_type(gen, name);
        const char* found = name;
        if (!rt) {
            const char* dot = strrchr(name, '.');
            if (dot && dot[1]) {
                const char* norm = codegen_normalise_callee(name);
                if (gen->program && find_function_definition_by_name(gen->program, norm)) return 0;
                rt = lookup_extern_return_type(gen, norm);
                found = norm;
                if (!rt) {
                    rt = lookup_extern_return_type(gen, dot + 1);
                    found = dot + 1;
                }
            }
        }
        /* #4158: `-> T[] @aether` returns the slice itself, length and all. */
        return rt && type_is_slice(rt) && !is_aether_extern_return(gen, found);
    }
    if (expr->type == AST_MEMBER_ACCESS && !gen->generating_lvalue) {
        return struct_def_is_extern(member_base_struct_def(gen, expr));
    }
    return 0;
}

/* Re-entrancy guard for the view wrap below: the node being wrapped is
 * generated once more through the ordinary path. */
static const ASTNode* g_slice_view_wrapping = NULL;
/* The enforce call whose site tag is being emitted (see AST_FUNCTION_CALL). */
static const ASTNode* g_sandbox_site_wrapping = NULL;
/* The comparison whose operand temporaries are open (see
 * AST_BINARY_EXPRESSION): it is generated once more inside them. */
static const ASTNode* g_operand_temps_wrapping = NULL;

/* #3549: is `e` a comparison? It borrows its operands as a call borrows its
 * arguments: a fresh string compared (`f() == "x"`, `os.getenv(k) != null`)
 * is released once the comparison has read it. */
static int is_comparison(const ASTNode* e) {
    static const char* const ops[] = { "==", "!=", "<", "<=", ">", ">=", NULL };
    if (!e || e->type != AST_BINARY_EXPRESSION || e->child_count != 2 || !e->value) return 0;
    for (int i = 0; ops[i]; i++)
        if (strcmp(e->value, ops[i]) == 0) return 1;
    return 0;
}

/* The block of a call's trailing DSL closure, or NULL. A closure the
 * function declares a `fn` parameter for, where the block sits, is an
 * ordinary argument, not a DSL block (the same test the argument loop of
 * the call path applies). */
ASTNode* trailing_dsl_block(CodeGenerator* gen, ASTNode* call) {
    if (!call || call->type != AST_FUNCTION_CALL) return NULL;
    for (int i = 0; i < call->child_count; i++) {
        ASTNode* arg = call->children[i];
        if (!arg || arg->type != AST_CLOSURE || !arg->value ||
            strcmp(arg->value, "trailing") != 0) continue;
        if (call->value && gen->program) {
            ASTNode* fdef = find_function_definition_by_name(gen->program, call->value);
            if (fdef) {
                int pi = 0;
                for (int fj = 0; fj < fdef->child_count; fj++) {
                    ASTNode* p = fdef->children[fj];
                    if (p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK) continue;
                    if (pi == i && p->node_type && p->node_type->kind == TYPE_FUNCTION)
                        return NULL;
                    pi++;
                }
            }
        }
        for (int bi = 0; bi < arg->child_count; bi++) {
            if (arg->children[bi] && arg->children[bi]->type == AST_BLOCK)
                return arg->children[bi];
        }
    }
    return NULL;
}

/* A plain function's trailing block has the call's value as its context,
 * which a context can hold when it is a number or a pointer. A struct, a
 * tuple, an optional, a sum, an array, a closure or a lane value is none (C
 * refused the cast to a pointer): its block runs with no context, as the
 * block of a function that returns nothing does. */
int call_value_is_context(CodeGenerator* gen, ASTNode* call) {
    Type* t = call ? call->node_type : NULL;
    if ((!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_VOID) && call && call->value) {
        ASTNode* def = find_function_definition_by_name(gen->program,
                                                        codegen_normalise_callee(call->value));
        t = def ? fn_result_type(gen, def) : NULL;
    }
    if (!t) return 1;
    switch (t->kind) {
        case TYPE_STRUCT: case TYPE_TUPLE: case TYPE_OPTIONAL: case TYPE_SUM: case TYPE_ARRAY:
            return 0;
        case TYPE_FUNCTION:
            return t->is_fnptr;
        case TYPE_F32X4: case TYPE_F64X2: case TYPE_I32X4: case TYPE_I64X2: case TYPE_I16X8:
        case TYPE_F32X8: case TYPE_I32X8: case TYPE_F64X4: case TYPE_I64X4:
            return 0;
        default:
            return 1;
    }
}

/* The result type of the function being written, in the value of a `return E
 * from f` too, whose own type is f's. */
static Type* own_result_type(CodeGenerator* gen) {
    return gen->return_from ? gen->return_from_own_type : gen->current_func_return_type;
}

/* --- Values computed ahead of their statement (#2765) --------------------
 *
 * Three constructs run statements as part of an expression: an `or` whose
 * handler is a block, a `!` that propagates an error by returning, and a
 * call with a trailing block where its value is used. As expressions they
 * are GNU statement expressions, which only GCC-compatible compilers take.
 * Instead each runs as statements ahead of its statement (generate_statement
 * finds them: stmt_control_prelude), its value left in a temporary, and the
 * statement reads the temporary where the construct was. What the statement
 * evaluates before one is evaluated ahead of it too (#2798, below): the same
 * order of evaluation, in plain C. Where that cannot be done (see
 * ctl_linearize) it stays a statement expression.
 *
 * g_ctl_emitting is the construct whose statements are being emitted;
 * g_ctl_subs maps each one done to the text of its value, until its
 * statement ends. */
static const ASTNode* g_ctl_emitting = NULL;
static ArgDrainSub* g_ctl_subs = NULL;
static int g_ctl_count = 0;
static int g_ctl_cap = 0;

static const char* ctl_lookup(const ASTNode* node) {
    for (int i = g_ctl_count - 1; node && i >= 0; i--)
        if (g_ctl_subs[i].node == node) return g_ctl_subs[i].name;
    return NULL;
}

static void ctl_bind(ASTNode* node, const char* text) {
    if (g_ctl_count >= g_ctl_cap) {
        int cap = g_ctl_cap ? g_ctl_cap * 2 : 8;
        g_ctl_subs = (ArgDrainSub*)aether_xrealloc(g_ctl_subs, sizeof(ArgDrainSub) * (size_t)cap);
        g_ctl_cap = cap;
    }
    g_ctl_subs[g_ctl_count].node = node;
    g_ctl_subs[g_ctl_count].name = strdup(text);
    if (!g_ctl_subs[g_ctl_count].name) {
        fprintf(stderr, "Fatal: out of memory binding a value\n");
        exit(1);
    }
    g_ctl_count++;
}

int control_prelude_depth(void) {
    return g_ctl_count;
}

void control_prelude_end(int depth) {
    while (g_ctl_count > depth) {
        g_ctl_count--;
        free(g_ctl_subs[g_ctl_count].name);
    }
}

/* The C type of the value of call `call` with a trailing block: its checked
 * type, else the type its definition returns (fn_result_type); NULL when
 * neither names one. */
static const char* trailing_call_c_type(CodeGenerator* gen, ASTNode* call) {
    Type* t = call->node_type;
    if (t && t->kind != TYPE_UNKNOWN && t->kind != TYPE_VOID) return get_c_type(t);
    if (!call->value || !gen->program) return NULL;
    ASTNode* def = find_function_definition_by_name(gen->program,
                                                    codegen_normalise_callee(call->value));
    Type* r = def ? fn_result_type(gen, def) : NULL;
    return r ? get_c_type(r) : NULL;
}

/* The type of the value of `match` operand `m` (ast_match_is_operand): its
 * checked type, else the first value an arm gives. */
static Type* match_operand_type(ASTNode* m) {
    Type* t = m->node_type;
    if (t && t->kind != TYPE_UNKNOWN && t->kind != TYPE_VOID) return t;
    t = match_value_type(m);
    return t && t->kind != TYPE_UNKNOWN && t->kind != TYPE_VOID ? t : NULL;
}

/* --- Depth (#3574) ----------------------------------------------------------
 *
 * C compilers refuse an expression nested past a fixed depth (Clang 256
 * brackets), and an expression's C nests about as its tree does: a call in
 * a call, a cast of a cast, `!` of `!`, a segment of an interpolation in an
 * interpolation, each one to four brackets deeper. The parser takes trees
 * far deeper (AETHER_MAX_PARSE_DEPTH), and some it builds a link a token
 * (`x.f().f()`, `x as int as long`), whatever the depth.
 *
 * So every DEPTH_STEP levels of a statement's expression a node is run
 * ahead of the statement into a temporary, the way a construct that runs
 * statements is (ctl_linearize: what the statement evaluates before it
 * first, a part that runs on a test under that test), and the statement
 * reads the temporary: no stretch of the C is deeper than DEPTH_STEP
 * levels. A left chain of one operator, which C writes flat or
 * emit_chain_by_links writes link by link, counts as one level, and so
 * does an `else if` chain of an `if` expression, which ctl_if_chain writes
 * flat. The nodes are found once, before the program is written
 * (codegen_mark_depth). */
#define DEPTH_STEP 24
/* Links of an `if` expression's `else if` chain past which it is written
 * flat, ahead of its statement (ctl_if_chain). */
#define IF_CHAIN_LINKS 16

static const void** g_depth_keys = NULL;
static int g_depth_cap = 0;
static int g_depth_count = 0;

static unsigned depth_hash(const void* p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 17;
    x *= (uintptr_t)0x9E3779B97F4A7C15ULL;
    x ^= x >> 29;
    return (unsigned)x;
}

static void depth_put(const void* p);

static void depth_grow(void) {
    const void** old = g_depth_keys;
    int old_cap = g_depth_cap;
    g_depth_cap = old_cap ? old_cap * 2 : 64;
    g_depth_keys = (const void**)calloc((size_t)g_depth_cap, sizeof(void*));
    if (!g_depth_keys) {
        fprintf(stderr, "Fatal: out of memory marking deep expressions\n");
        exit(1);
    }
    g_depth_count = 0;
    for (int i = 0; i < old_cap; i++)
        if (old[i]) depth_put(old[i]);
    free(old);
}

static void depth_put(const void* p) {
    if ((g_depth_count + 1) * 2 > g_depth_cap) depth_grow();
    unsigned m = (unsigned)g_depth_cap - 1;
    unsigned i = depth_hash(p) & m;
    while (g_depth_keys[i] && g_depth_keys[i] != p) i = (i + 1) & m;
    if (!g_depth_keys[i]) {
        g_depth_keys[i] = p;
        g_depth_count++;
    }
}

static int depth_marked(const ASTNode* p) {
    if (!g_depth_count || !p) return 0;
    unsigned m = (unsigned)g_depth_cap - 1;
    unsigned i = depth_hash(p) & m;
    while (g_depth_keys[i]) {
        if (g_depth_keys[i] == p) return 1;
        i = (i + 1) & m;
    }
    return 0;
}

/* A node of an expression: its children are a level deeper. Anything else
 * (a statement, a block, a closure's body, a `match` operand's arms) starts
 * its children afresh. */
static int depth_expr_node(const ASTNode* n) {
    switch (n->type) {
        case AST_FUNCTION_CALL: case AST_BINARY_EXPRESSION: case AST_UNARY_EXPRESSION:
        case AST_TUPLE_UNWRAP: case AST_ARRAY_LITERAL: case AST_TUPLE_LITERAL:
        case AST_ARRAY_ACCESS: case AST_MEMBER_ACCESS: case AST_STRUCT_LITERAL:
        case AST_STRING_INTERP: case AST_PTR_AS_STRUCT_CAST: case AST_SLICE_EXPR:
        case AST_SLICE_FROM_ARRAY: case AST_SLICE_TO_PTR: case AST_PTR_AS_ARRAY_CAST:
        case AST_PTR_AS_FN_CAST: case AST_IF_EXPRESSION: case AST_VALUE_CAST:
        case AST_NULL_COALESCE: case AST_OPTIONAL_CHAIN: case AST_OR_ELSE:
        case AST_MESSAGE_CONSTRUCTOR: case AST_FIELD_INIT: case AST_SEND_ASK: case AST_NAMED_ARG:
            return 1;
        default:
            return 0;
    }
}

static int if_chain_links(const ASTNode* e) {
    int n = 0;
    while (e && e->type == AST_IF_EXPRESSION && e->child_count >= 3) {
        n++;
        e = e->children[2];
    }
    return n;
}

/* The value types of an `if` expression whose chain ctl_if_chain writes
 * flat into one temporary: a number, a bool or an enum, which a consumer
 * reads as it is. A string, an optional, a struct, a closure, a tuple or a
 * slice its consumers take branch by branch (a fresh value moved in, a
 * borrowed one retained or copied, each arm wrapped), which one temporary
 * holding whichever branch ran cannot say. */
static int if_chain_flat_type(const Type* t) {
    while (t && t->kind == TYPE_ISOLATED) t = t->element_type;
    if (!t) return 0;
    switch (t->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32: case TYPE_UINT16:
        case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: case TYPE_FLOAT: case TYPE_FLOAT32:
        case TYPE_ENUM:
            return 1;
        default:
            return 0;
    }
}

/* #3574: does a consumer take `if` expression `e` branch by branch (each
 * arm wrapped, taken or coerced on its own)? Not one evaluated ahead of its
 * statement already (ctl_if_chain, an operand evaluated ahead in order): its
 * temporary holds the value of the branch that ran, and is read as any value
 * is. Taken branch by branch, its chain was written again inline: every
 * condition ran twice. */
int if_takes_by_branch(ASTNode* e) {
    return e && e->type == AST_IF_EXPRESSION && e->child_count >= 3 && !order_bound(e);
}

/* A node a temporary of its statement can hold in its place: one whose
 * value is a scalar, a pointer or a string made fresh (an interpolation, a
 * call returning a string of its own), and that is no construct of its own
 * (a store, `&&`, `||`, `++`, a call with a trailing block, a slice
 * ownership intrinsic). */
static int depth_holdable(CodeGenerator* gen, ASTNode* n) {
    switch (n->type) {
        case AST_FUNCTION_CALL:
            if (!n->value || strcmp(n->value, "select") == 0 ||
                strncmp(n->value, "__slice_", 8) == 0 || trailing_dsl_block(gen, n))
                return 0;
            for (int i = 0; i < n->child_count; i++)
                if (n->children[i] && n->children[i]->type == AST_CLOSURE &&
                    n->children[i]->value && strcmp(n->children[i]->value, "trailing") == 0)
                    return 0;
            break;
        case AST_BINARY_EXPRESSION:
            if (!n->value || is_assignment_op(n->value) || strcmp(n->value, "&&") == 0 ||
                strcmp(n->value, "||") == 0)
                return 0;
            break;
        case AST_UNARY_EXPRESSION:
            if (!n->value || strcmp(n->value, "++") == 0 || strcmp(n->value, "--") == 0) return 0;
            break;
        case AST_VALUE_CAST: case AST_STRING_INTERP: case AST_ARRAY_ACCESS: case AST_MEMBER_ACCESS:
            break;
        default:
            return 0;
    }
    Type* t = n->node_type;
    if (!t) return 0;
    switch (t->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32: case TYPE_UINT16:
        case TYPE_UINT8: case TYPE_BYTE: case TYPE_BOOL: case TYPE_FLOAT: case TYPE_ENUM:
        case TYPE_PTR:
            break;
        case TYPE_STRING:
            /* A string a place holds may be replaced before the statement
             * reads it; only a fresh one is held. */
            if (n->type == AST_STRING_INTERP) break;
            if (n->type == AST_FUNCTION_CALL && is_heap_string_expr(gen, n) &&
                !string_reads_place(gen, n))
                break;
            return 0;
        default:
            return 0;
    }
    return order_c11_type(n) != NULL;
}

/* Is child `i` of `n` a place `n` writes or takes the address of: the
 * operand of `++`, `--` or `&`, the target of a store or a compound
 * assignment, or what a slice ownership intrinsic grows, sets or empties?
 * Held in a temporary, the write or the address would land on the
 * temporary: `n[0]++` would have incremented a copy. */
static int depth_place_child(const ASTNode* n, int i) {
    switch (n->type) {
        case AST_UNARY_EXPRESSION:
            return i == 0 && n->value &&
                   (strcmp(n->value, "++") == 0 || strcmp(n->value, "--") == 0 ||
                    strcmp(n->value, "&") == 0);
        case AST_BINARY_EXPRESSION:
            return i == 0 && n->value && is_assignment_op(n->value);
        case AST_ASSIGNMENT: case AST_COMPOUND_ASSIGNMENT:
            return i == 0;
        case AST_FUNCTION_CALL:
            return n->value && strncmp(n->value, "__slice_", 8) == 0;
        default:
            return 0;
    }
}

/* `n` at `depth` levels into its statement's expression; `pending`, the
 * next node that can be held is; `in_chain`, `n` is a link of an `if`
 * expression's `else if` chain written flat, each of whose conditions and
 * values is a statement of its own there; `place`, `n` is (in) a place a
 * write or an address takes (depth_place_child), where nothing is held:
 * its object would be taken out of the place with it. */
static void depth_walk(CodeGenerator* gen, ASTNode* n, int depth, int pending, int in_chain,
                       int place) {
    if (!n) return;
    if (place) {
        for (int i = 0; i < n->child_count; i++) depth_walk(gen, n->children[i], 0, 0, 0, 1);
        return;
    }
    if (!depth_expr_node(n)) {
        for (int i = 0; i < n->child_count; i++)
            depth_walk(gen, n->children[i], 0, 0, 0, depth_place_child(n, i));
        return;
    }
    if (!in_chain && n->type == AST_IF_EXPRESSION && if_chain_links(n) > IF_CHAIN_LINKS &&
        if_chain_flat_type(n->node_type)) {
        depth_put(n);
        in_chain = 1;
    }
    if (!in_chain && pending && depth_holdable(gen, n)) {
        depth_put(n);
        pending = 0;
    }
    for (int i = 0; i < n->child_count; i++) {
        ASTNode* c = n->children[i];
        if (!c) continue;
        if (depth_place_child(n, i)) {
            depth_walk(gen, c, 0, 0, 0, 1);
            continue;
        }
        if (in_chain) {
            if (i == 2 && c->type == AST_IF_EXPRESSION && c->child_count >= 3)
                depth_walk(gen, c, depth, 0, 1, 0);
            else
                depth_walk(gen, c, 0, 0, 0, 0);
            continue;
        }
        /* A left chain of an operator, an `if` expression's `else if`
         * chain: one level whatever their length. */
        int same = (n->type == AST_BINARY_EXPRESSION && i == 0 && c->type == AST_BINARY_EXPRESSION) ||
                   (n->type == AST_IF_EXPRESSION && i == 2 && c->type == AST_IF_EXPRESSION);
        int d = same ? depth : depth + 1;
        depth_walk(gen, c, d, pending || (!same && d % DEPTH_STEP == 0), 0, 0);
    }
}

void codegen_mark_depth(CodeGenerator* gen, ASTNode* program) {
    free(g_depth_keys);
    g_depth_keys = NULL;
    g_depth_cap = 0;
    g_depth_count = 0;
    depth_walk(gen, program, 0, 0, 0, 0);
}

/* Is `e` one of the three constructs, in the form that runs statements, and
 * one emit_control_prelude can run ahead of its statement? A `match` used
 * as an operand (#2993) is a fourth: it is a statement whatever its form.
 * is_control_value: that, or a node held ahead of its statement for its
 * depth (#3574). */
static int is_control_construct(CodeGenerator* gen, ASTNode* e);

int is_control_value(CodeGenerator* gen, ASTNode* e) {
    return is_control_construct(gen, e) || depth_marked(e);
}

static int is_control_construct(CodeGenerator* gen, ASTNode* e) {
    if (!e) return 0;
    /* #2974: try_send(ref, Msg { ... }), a send written as statements. */
    if (e->type == AST_SEND_FIRE_FORGET)
        return e->annotation && strcmp(e->annotation, "try_send") == 0;
    if (e->type == AST_MATCH_STATEMENT) return ast_match_is_operand(e) && match_operand_type(e);
    if (e->type == AST_OR_ELSE) {
        if (e->child_count < 2 || !e->children[1] || e->children[1]->type != AST_BLOCK) return 0;
        Type* tup = e->children[0] ? e->children[0]->node_type : NULL;
        return tup && tup->kind == TYPE_TUPLE && tup->tuple_count >= 2 && tup->tuple_types[0];
    }
    if (e->type == AST_TUPLE_UNWRAP) {
        Type* tup = e->child_count > 0 && e->children[0] ? e->children[0]->node_type : NULL;
        Type* own = own_result_type(gen);
        return tup && tup->kind == TYPE_TUPLE && tup->tuple_count >= 2 && own && own->is_result;
    }
    if (e->type == AST_FUNCTION_CALL) {
        /* The call whose block its statement runs itself: plain by now,
         * unless it is a builder's whose block has yet to run. */
        if (e == gen->trailing_stmt_call)
            return call_may_return_from(e) &&
                   (builder_call_configured(e) || !is_builder_func_reg(gen, e->value));
        ASTNode* block = trailing_dsl_block(gen, e);
        if (call_may_return_from(e) && !block) return 1;
        if (!block || block->child_count == 0 || !trailing_call_c_type(gen, e)) return 0;
        /* A call generate_expression wraps before it reaches the block (its
         * arguments evaluated in order, its result taken as owned or
         * copied) is left as it is: the wrap reads what the call does
         * inside it. A struct result the statement holds in a temporary of
         * its own moves into that where it is read (ctl_lookup's reader). */
        OrderOps room;
        order_ops_init(&room, order_operand_room(e));
        int n = order_operands(e, room.ops, room.cap);
        /* A builder's lowering orders its arguments itself, after its
         * block (ctl_builder_args). */
        int ordered = n >= 2 && !(e->value && is_builder_func_reg(gen, e->value)) &&
                      order_hoist_set(gen, room.ops, n, room.hoist);
        order_ops_free(&room);
        if (ordered) return 0;
        return !call_returns_view_of_temp(gen, e) &&
               !call_returns_tuple_view_of_temp(gen, e) && !expr_is_c_view_of_slice(gen, e);
    }
    return 0;
}

static int emit_trailing_call_expression(CodeGenerator* gen, ASTNode* call);

/* ---- `return E from f` (analysis/return_from.c) ----
 *
 * A call that may leave through a function further out passes the address of
 * that function's slot, and is followed by a look at it: a full slot means
 * the value the call gave is none, and this function returns too. So the
 * call is a construct that runs statements, as a `!` that propagates is: it
 * runs ahead of its statement with what the statement evaluates before it,
 * and what comes after it in the statement is not reached. */
static int is_from_slot(const ASTNode* arg) {
    return arg && arg->type == AST_IDENTIFIER && arg->value &&
           strncmp(arg->value, RETURN_FROM_SLOT, sizeof(RETURN_FROM_SLOT) - 1) == 0;
}

int call_may_return_from(const ASTNode* call) {
    if (!call || call->type != AST_FUNCTION_CALL) return 0;
    for (int i = call->child_count - 1; i >= 0; i--)
        if (is_from_slot(call->children[i])) return 1;
    return 0;
}

void emit_from_leave(CodeGenerator* gen) {
    /* C's zero, which owns nothing: the caller looks at the slot first. */
    Type* rt = fn_result_type(gen, gen->current_function);
    if (rt) print_line(gen, "return (%s){0};", c_result_type(rt));
    else print_line(gen, "return;");
}

void emit_from_checks(CodeGenerator* gen, ASTNode* call) {
    const char* own = NULL;
    const char* test = NULL;
    for (int i = 0; i < call->child_count; i++) {
        if (!is_from_slot(call->children[i])) continue;
        const char* f = call->children[i]->value + sizeof(RETURN_FROM_SLOT) - 1;
        if (gen->current_function && gen->current_function->value &&
            strcmp(gen->current_function->value, f) == 0) {
            own = f;
            continue;
        }
        const char* one = cg_internf("((_AeFrom_%s*)" RETURN_FROM_SLOT "%s)->set", f, f);
        test = test ? cg_internf("%s || %s", test, one) : one;
    }
    /* Each on a line of its own: a defer's body may carry a `#line`. */
    if (test) {
        fprintf(gen->output, "if (%s) {\n", test);
        gen->indent_level++;
        DeferExit prev_exit = gen->defer_exit;
        gen->defer_exit = DEFER_EXIT_ERROR;
        emit_all_defers(gen);
        gen->defer_exit = prev_exit;
        emit_try_pops_for_nonlocal_exit(gen);
        emit_from_leave(gen);
        gen->indent_level--;
        print_line(gen, "}");
    }
    if (own) {
        /* The call this function was returned from: what it was given is its
         * result, and it ends as its own `return` of that ends it. */
        Type* rt = fn_result_type(gen, gen->current_function);
        fprintf(gen->output, "if (_ae_slot_%s.set) {\n", own);
        gen->indent_level++;
        print_line(gen, "%s _ae_builder_ret = _ae_slot_%s.val;", get_c_type(rt), own);
        DeferExit prev_exit = gen->defer_exit;
        const char* prev_slot = gen->defer_err_slot;
        gen->defer_exit = DEFER_EXIT_RUNTIME;
        gen->defer_err_slot = cg_internf("_ae_builder_ret._%d", rt->tuple_count - 1);
        emit_all_defers(gen);
        gen->defer_exit = prev_exit;
        gen->defer_err_slot = prev_slot;
        emit_try_pops_for_nonlocal_exit(gen);
        print_line(gen, "return _ae_builder_ret;");
        gen->indent_level--;
        print_line(gen, "}");
    }
}

/* The call itself is being written: what wraps it is already. */
static const ASTNode* g_from_call = NULL;

/* `call`, then the look at what it may have been left through: statements
 * ahead of its own when it is run there (emit_control_prelude), else a
 * statement expression. Its value is taken before the look, and read only
 * past it. */
static void emit_from_call(CodeGenerator* gen, ASTNode* call) {
    static int seq = 0;
    int as_stmts = g_ctl_emitting == call;
    const ASTNode* saved_call = g_from_call;
    ASTNode* def = call->value && gen->program
        ? find_function_definition_by_name(gen->program, codegen_normalise_callee(call->value)) : NULL;
    Type* rt = def ? fn_result_type(gen, def) : NULL;
    const char* v = rt ? cg_internf("_ae_fc%d", seq++) : NULL;
    if (as_stmts) {
        if (v) hoist_declare(gen, c_result_type(rt), v);
        print_indent(gen);
    } else {
        fprintf(gen->output, "({ ");
        if (v) fprintf(gen->output, "%s %s; ", c_result_type(rt), v);
    }
    if (v) fprintf(gen->output, "%s = ", v);
    g_from_call = call;
    generate_expression(gen, call);
    g_from_call = saved_call;
    fprintf(gen->output, ";\n");
    if (as_stmts) print_indent(gen);
    emit_from_checks(gen, call);
    if (as_stmts) ctl_bind(call, v ? v : "((void)0)");
    else fprintf(gen->output, "%s; })", v ? v : "(void)0");
}

/* #2993: `match` operand `m` (ast_match_is_operand) runs as the statement
 * it is, ahead of the statement it is in (emit_control_prelude), each arm
 * storing its value into a temporary that the expression reads where the
 * `match` stands. A temporary of an owning type owns what it holds: each
 * arm's value is taken into it and the value it held before dropped (R2,
 * R3), so a pass of a loop that runs it again releases the last one, and
 * its scope's exits release it; the expression reads it as it reads a
 * local. A fixed-size array is an array of its own, which each arm fills
 * (emit_array_fill), since C assigns no arrays. Where nothing can be
 * declared ahead of the statement (no statement), a statement expression
 * holds the same, its value read as the arm gave it. */
static int g_match_operand_seq = 0;

static void emit_match_operand(CodeGenerator* gen, ASTNode* m) {
    const char* done = ctl_lookup(m);
    if (done) {
        fprintf(gen->output, "%s", done);
        return;
    }
    Type* vt = match_operand_type(m);
    int arr = vt && type_is_sized_array(vt) && vt->element_type;
    const char* ct = vt ? get_c_type(arr ? vt->element_type : vt) : "int";
    const char* dims = arr ? cg_internf("[%d]", vt->array_size) : "";
    int as_stmts = g_ctl_emitting == m;
    int owns = vt && own_type_owns(gen, vt) &&
               (as_stmts || (hoist_ready(gen) && vt->kind != TYPE_STRING && !arr));
    /* #4305: a slice's temporary holds the reference its arms give it. It is
     * the enclosing statement's where the `match` is a statement expression
     * too, so its block releases it. */
    int holds = hoist_ready(gen) && type_is_slice(vt) &&
                annotation_has_marker(m->annotation, "match_holds");
    const char* tmp = cg_internf("_ae_g_mv%d", g_match_operand_seq++);
    if (!as_stmts) fprintf(gen->output, "({\n");
    if (holds) {
        hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", tmp, tmp));
        push_scoped_slice_free(gen, tmp);
    } else if (as_stmts || owns) {
        /* Zeroed: an owning store drops what the temporary held, nothing
         * the first time. Its release is armed before the arms run, so an
         * arm that leaves (`return`, `break`) releases what an earlier pass
         * left in it. */
        hoist_append_text(gen, cg_internf("%s %s%s = {0}; ", ct, tmp, dims));
        if (owns && vt->kind == TYPE_STRING) {
            print_indent(gen);
            fprintf(gen->output, "aether_unwind_track_str_place((const void*)&%s, NULL);\n", tmp);
            push_scoped_temp_free(gen, tmp);
        } else if (owns) {
            push_own_drop(gen, tmp, vt, m->line, m->column);
        }
    }
    if (!as_stmts && !holds && !owns) fprintf(gen->output, "%s %s%s = {0};\n", ct, tmp, dims);
    const char* saved_var = gen->match_result_var;
    int saved_string = gen->match_result_string;
    const char* saved_struct = gen->match_result_struct;
    int saved_replace = gen->match_result_replace;
    Type* saved_cell = gen->match_result_cell;
    Type* saved_opt = gen->match_result_opt;
    Type* saved_own = gen->match_result_own;
    ASTNode* saved_bound = gen->match_result_bound;
    gen->match_result_bound = NULL;
    Type* saved_type = gen->match_result_type;
    gen->match_result_type = vt;   /* #2996: a variant arm wrapped into a sum */
    gen->match_result_var = tmp;
    gen->match_result_string = 0;
    gen->match_result_struct = NULL;
    gen->match_result_replace = 0;
    gen->match_result_cell = NULL;
    gen->match_result_own = owns || arr || holds ? vt : NULL;
    gen->match_result_opt = !owns && vt && vt->kind == TYPE_OPTIONAL ? vt : NULL;
    generate_statement(gen, m);
    gen->match_result_var = saved_var;
    gen->match_result_string = saved_string;
    gen->match_result_struct = saved_struct;
    gen->match_result_replace = saved_replace;
    gen->match_result_cell = saved_cell;
    gen->match_result_opt = saved_opt;
    gen->match_result_own = saved_own;
    gen->match_result_bound = saved_bound;
    gen->match_result_type = saved_type;
    if (!as_stmts) {
        fprintf(gen->output, "%s; })", tmp);
        return;
    }
    ctl_bind(m, tmp);
}

/* Run `e` (is_control_value) as statements here, ahead of its statement,
 * and bind its value: `discarded`, the statement throws the value away, so
 * it reads it as a void expression. Returns 0, emitting nothing, for any
 * other node or when temporaries cannot be declared ahead of the
 * statement. */
int emit_control_prelude(CodeGenerator* gen, ASTNode* e, int discarded) {
    if (!hoist_ready(gen) || !is_control_construct(gen, e)) return 0;
    int mark = g_ctl_count;
    const ASTNode* saved = g_ctl_emitting;
    g_ctl_emitting = e;
    /* A call goes straight to its block's lowering: nothing wraps it here
     * (is_control_value). */
    if (e->type == AST_FUNCTION_CALL && e != gen->trailing_stmt_call && trailing_dsl_block(gen, e))
        emit_trailing_call_expression(gen, e);
    else if (e->type == AST_FUNCTION_CALL) emit_from_call(gen, e);
    else generate_expression(gen, e);
    g_ctl_emitting = saved;
    /* A call's own value the statement may still have to give back. */
    if (g_ctl_count > mark && discarded && !call_may_return_from(e)) {
        char* v = g_ctl_subs[g_ctl_count - 1].name;
        g_ctl_subs[g_ctl_count - 1].name = strdup(cg_internf("(void)%s", v));
        free(v);
    }
    return g_ctl_count > mark;
}

/* --- The same anywhere in a statement (#2798) ----------------------------
 *
 * A construct that is not the first thing its statement evaluates runs
 * ahead of the statement too, once everything the statement evaluates
 * before it has been: each operand to its left (an earlier argument, the
 * left side of an operation, an earlier field) is evaluated into a
 * temporary first, in source order, and read from there (bound as an
 * operand evaluated ahead is, #2478). A construct on the right of `&&` or
 * `||` runs only when that side would: the operation becomes an `if` ahead
 * of the statement, its value a temporary. So does one in a part of an
 * expression that runs on a test (a branch of an `if` expression, the
 * default of `??`, an `or` handler that is an expression): the test's
 * operands are evaluated first, and the part under the same test, into a
 * temporary the expression reads where it reads the part. A loop condition
 * holding one is evaluated, with it, at the top of each pass (the loop
 * emitters).
 *
 * ctl_contains: does `e` hold such a construct? A closure literal's body,
 * a block's and a match's statements see to their own: a `match` operand is
 * one, and one that is not an operand is its statement's. */
int ctl_contains(CodeGenerator* gen, ASTNode* e) {
    if (!e || e->type == AST_CLOSURE || e->type == AST_BLOCK) return 0;
    if (is_control_value(gen, e)) return 1;
    if (e->type == AST_MATCH_STATEMENT) return 0;
    for (int i = 0; i < e->child_count; i++)
        if (ctl_contains(gen, e->children[i])) return 1;
    return 0;
}

/* Is `call` (one with a trailing block) a builder's, whose block runs
 * before its arguments are evaluated? */
static int trailing_call_is_builder(CodeGenerator* gen, ASTNode* call) {
    return call->value && is_builder_func_reg(gen, call->value);
}

/* How a slice operand evaluated ahead of its statement is held while the
 * statements after it run (#4305), which may store into the place it was read
 * from or leave the function: a place's slice (or a view or a branch of one)
 * is given a reference of its own (SLICE_AHEAD_READ), an argument the call
 * would release is the temporary's to release instead (SLICE_AHEAD_ARG), and
 * any other value that hands its reference over is kept by the temporary
 * until the expression takes it (SLICE_AHEAD_GIVEN). 0: held already, or
 * nothing counts it. */
enum { SLICE_AHEAD_READ = 1, SLICE_AHEAD_ARG, SLICE_AHEAD_GIVEN };

static int slice_ahead_kind(CodeGenerator* gen, ASTNode* op) {
    if (!hoist_ready(gen) || !type_is_slice(op->node_type) ||
        annotation_has_marker(op->annotation, "slice_stmt_temp"))
        return 0;
    if (annotation_has_marker(op->annotation, "slice_temp")) return SLICE_AHEAD_ARG;
    switch (op->type) {
        case AST_IDENTIFIER: case AST_MEMBER_ACCESS: case AST_ARRAY_ACCESS:
            return SLICE_AHEAD_READ;
        case AST_IF_EXPRESSION:
            return annotation_has_marker(op->annotation, "slice_given")
                   ? SLICE_AHEAD_GIVEN : SLICE_AHEAD_READ;
        case AST_VALUE_CAST:
            return op->child_count > 0 ? slice_ahead_kind(gen, op->children[0]) : 0;
        case AST_SLICE_EXPR: {
            ASTNode* b = op;
            while (b && b->type == AST_SLICE_EXPR && b->child_count > 0) b = b->children[0];
            if (!b || type_is_sized_array(b->node_type)) return 0;
            return slice_ahead_kind(gen, b);
        }
        case AST_FUNCTION_CALL:
            return op->value && strcmp(op->value, "__slice_lend") == 0 ? 0 : SLICE_AHEAD_GIVEN;
        case AST_SEND_ASK: case AST_OR_ELSE: case AST_NULL_COALESCE:
            return SLICE_AHEAD_GIVEN;
        case AST_TUPLE_UNWRAP: {
            /* `f()!` hands over what the call did; `o!` is read out of its
             * place, which goes on holding it. */
            ASTNode* x = op->child_count > 0 ? op->children[0] : NULL;
            return x && (x->type == AST_FUNCTION_CALL || x->type == AST_SEND_ASK)
                   ? SLICE_AHEAD_GIVEN : SLICE_AHEAD_READ;
        }
        default:
            return 0;
    }
}

/* Is the slice `op` read from a place that goes on holding it, or a view or
 * a branch of one? */
static int slice_ahead_reads_place(CodeGenerator* gen, ASTNode* op) {
    return slice_ahead_kind(gen, op) == SLICE_AHEAD_READ;
}

static int ctl_hoist_slice(CodeGenerator* gen, ASTNode* op) {
    int kind = slice_ahead_kind(gen, op);
    if (!kind) return 0;
    const char* t = cg_internf("_ae_eo%d", g_order_counter++);
    hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", t, t));
    print_indent(gen);
    fprintf(gen->output, "(void)(");
    emit_slice_temp_set_open(gen, t);
    if (kind == SLICE_AHEAD_READ) fprintf(gen->output, "aether_slice_copy(");
    generate_expression(gen, op);
    if (kind == SLICE_AHEAD_READ) fprintf(gen->output, ")");
    emit_slice_temp_set_close(gen, t);
    fprintf(gen->output, ");\n");
    push_scoped_slice_free(gen, t);
    order_bind(op, kind == SLICE_AHEAD_GIVEN ? cg_internf("aether_slice_take(&%s)", t) : t);
    g_order_subs[g_order_count - 1].held = 1;
    return 1;
}

/* Evaluate operand `op` now, ahead of the statement, into a temporary the
 * statement reads: `_ae_eoN = (op);`. 0 when its type has no C spelling. */
static int ctl_emit_hoist(CodeGenerator* gen, ASTNode* op) {
    if (ctl_hoist_slice(gen, op)) return 1;
    int string = order_holds_string(gen, op);
    if (string || order_holds_composite(gen, op)) {
        const char* held = cg_internf("_ae_eo%d", g_order_counter++);
        print_indent(gen);
        if (string) order_hold_string(gen, op, held);
        else order_hold_composite(gen, op, held);
        fprintf(gen->output, ";\n");
        order_bind(op, held);
        return 1;
    }
    const char* ct = order_c11_type(op);
    if (!ct) return 0;
    const char* name = cg_internf("_ae_eo%d", g_order_counter++);
    hoist_declare(gen, ct, name);
    print_indent(gen);
    fprintf(gen->output, "%s = (", name);
    generate_expression(gen, op);
    fprintf(gen->output, ");\n");
    order_bind(op, name);
    return 1;
}

/* The same where there is something to evaluate: a literal, an operand
 * already bound, or a function of the program named as a value (a constant:
 * its call site writes the function's adapter, and a temporary of the
 * operand's type could not hold it) has nothing. */
static int ctl_hoist(CodeGenerator* gen, ASTNode* op) {
    if (!op || !order_hoistable(op) || order_bound(op) || ctl_lookup(op)) return 1;
    if (op->type == AST_IDENTIFIER && bare_top_level_fn(gen, op)) return 1;
    return ctl_emit_hoist(gen, op);
}

/* Operand `op` of `parent` (a call, or NULL) evaluated ahead: a field read
 * the call frees or keeps is handed over as it is read, as the ordering
 * wrapper hands it over (order_hoist_handoff); read into a plain temporary,
 * the field kept its tracker and its struct freed it a second time. */
static int ctl_hoist_operand(CodeGenerator* gen, ASTNode* parent, ASTNode* op) {
    /* A field the call frees or keeps: handed over to its temporary as it
     * is read (order_hoist_handoff), a statement ahead of the statement. */
    int kind = parent ? order_operand_hands_off(gen, parent, op) : 0;
    if (!kind || !op || order_bound(op) || ctl_lookup(op)) return ctl_hoist(gen, op);
    const char* name = cg_internf("_ae_eo%d", g_order_counter++);
    const char* own = emit_string_field_handover_ahead(gen, op, kind, NULL, name);
    order_bind(op, name);
    order_handover_add(gen, op, parent, push_handover_exit_free(gen, own, name), kind);
    return 1;
}

/* The operand of slice ownership's intrinsic `call` (slice_own.c) that is a
 * value: what `__slice_copy` and `__slice_lend` read, and what `__slice_set`,
 * `__slice_set_shared` and `__slice_push` store. NULL for the others, whose
 * operand is a place (`__slice_take`, `__slice_drop`, `__slice_hold`). */
static ASTNode* slice_intrinsic_value(ASTNode* call) {
    const char* f = call->value;
    if ((strcmp(f, "__slice_copy") == 0 || strcmp(f, "__slice_lend") == 0) &&
        call->child_count == 1)
        return call->children[0];
    if ((strcmp(f, "__slice_set") == 0 || strcmp(f, "__slice_set_shared") == 0 ||
         strcmp(f, "__slice_push") == 0) && call->child_count == 2)
        return call->children[1];
    return NULL;
}

/* The operands `e` evaluates unconditionally, in source order, into `ops`:
 * an operation whose C spelling leaves their order open (order_operands),
 * and the ones C orders or that have one: a unary operation's, a field's
 * or an element's object (and index), a tuple or array literal's elements, an
 * interpolation's segments, the operand of `!`, `??`, `?.` and `or` and an
 * `if` expression's condition (what they run otherwise is conditional). -1
 * for anything else. */
static int ctl_operands(CodeGenerator* gen, ASTNode* e, ASTNode** ops, int cap) {
    (void)gen;
    int n = 0;
    /* A consuming append reads the new element before it empties the
     * slice. Only the element can be evaluated ahead, not the place. */
    if (is_consuming_append(e) && e->child_count == 2) {
        ops[0] = e->children[1];
        return 1;
    }
    if (e->type == AST_FUNCTION_CALL && e->value && strncmp(e->value, "__slice_", 8) == 0) {
        /* #3568: slice ownership's intrinsics order their operands
         * themselves (order_operands lists none), and the place one names
         * is no value to read into a temporary; the value one copies,
         * lends, stores or pushes is its operand here. A `match` there (`ws
         * = match c { ... }`, copied) was a statement expression. */
        ASTNode* v = slice_intrinsic_value(e);
        if (!v) return -1;
        ops[0] = v;
        return 1;
    }
    if (e->type == AST_BINARY_EXPRESSION && e->child_count == 2 && e->value &&
        is_assignment_op(e->value)) {
        /* The target's indexes, then the value: a target with none
         * (`o.f = v`) is no operand list for order_operands. */
        n = order_target_operands(e->children[0], ops, 0, cap - 1);
        ops[n++] = e->children[1];
        return n;
    }
    switch (e->type) {
        case AST_FUNCTION_CALL: case AST_BINARY_EXPRESSION: case AST_SEND_FIRE_FORGET:
        case AST_SEND_ASK: case AST_STRUCT_LITERAL: case AST_MESSAGE_CONSTRUCTOR:
            n = order_operands(e, ops, cap);
            return n > 0 ? n : -1;
        case AST_UNARY_EXPRESSION: case AST_MEMBER_ACCESS: case AST_VALUE_CAST:
        case AST_TUPLE_UNWRAP: case AST_NULL_COALESCE: case AST_OR_ELSE:
        case AST_OPTIONAL_CHAIN: case AST_IF_EXPRESSION:
        case AST_SLICE_FROM_ARRAY: case AST_SLICE_TO_PTR:
            if (e->child_count < 1) return -1;
            ops[0] = e->children[0];
            return 1;
        case AST_ARRAY_ACCESS:
            if (e->child_count < 2) return -1;
            ops[0] = e->children[0];
            ops[1] = e->children[1];
            return 2;
        case AST_SLICE_EXPR:   /* `xs[lo..hi]`, either bound left out (#4305) */
            for (int i = 0; i < e->child_count && i < 3 && n < cap; i++)
                if (e->children[i]) ops[n++] = e->children[i];
            return n > 0 ? n : -1;
        case AST_TUPLE_LITERAL: case AST_ARRAY_LITERAL: case AST_STRING_INTERP:
            for (int i = 0; i < e->child_count; i++) {
                ASTNode* c = e->children[i];
                if (e->type == AST_STRING_INTERP && interp_segment_is_text(c)) continue;
                if (n == cap) return -1;
                ops[n++] = c;
            }
            return n;
        default:
            return -1;
    }
}

static int ctl_linearize(CodeGenerator* gen, ASTNode* e, int discarded);

/* Is there a construct in `c`, a child of an expression whose operands are
 * `ops`, that those operands do not reach? A listed operand is reached, and
 * so is a node made of listed operands only (a named argument, a field's
 * initializer, the message a send carries, an assignment's target); a
 * construct anywhere else is not (it runs on a condition the list does not
 * have, or in a part no list covers). */
static int ctl_unreached(CodeGenerator* gen, ASTNode* c, ASTNode** ops, int n) {
    if (!c || c->type == AST_CLOSURE || c->type == AST_BLOCK) return 0;
    for (int k = 0; k < n; k++)
        if (ops[k] == c) return 0;
    if (is_control_value(gen, c)) return 1;
    if (c->type == AST_MATCH_STATEMENT) return 0;
    for (int i = 0; i < c->child_count; i++)
        if (ctl_unreached(gen, c->children[i], ops, n)) return 1;
    return 0;
}

/* Operand `op` evaluated now into a temporary, a literal too (a test reads
 * it by name), as the C text that reads it; NULL when it cannot be. */
static const char* ctl_value_name(CodeGenerator* gen, ASTNode* op) {
    if (!op) return NULL;
    if (!order_bound(op) && !ctl_lookup(op) &&
        (order_hoistable(op) || op->type == AST_LITERAL) && !ctl_emit_hoist(gen, op))
        return NULL;
    const char* name = order_lookup(op);
    if (!name) name = ctl_lookup(op);
    if (!name) name = arg_drain_lookup(op);
    return name;
}

/* `c`, a part of an expression that runs only when `test` holds (a C
 * condition on operands already evaluated into temporaries, the one the
 * expression tests), run under that test ahead of the statement, its
 * constructs and then its value into a temporary: the expression reads the
 * temporary on the path where it was set. */
static int ctl_guarded(CodeGenerator* gen, const char* test, ASTNode* c) {
    print_indent(gen);
    fprintf(gen->output, "if (%s) {\n", test);
    int ok = ctl_linearize(gen, c, 0) && ctl_hoist(gen, c);
    print_indent(gen);
    fprintf(gen->output, "}");
    /* The expression reads the temporary only where the test holds, which
     * a C compiler cannot always tell (-Wmaybe-uninitialized): it is zero
     * on the other path. */
    const char* name = order_lookup(c);
    if (!name) name = ctl_lookup(c);
    const char* ct = order_c11_type(c);
    /* One that holds a slice was declared empty, and is its block's to
     * release. */
    int held = order_held(c) || (c->type == AST_MATCH_STATEMENT &&
                                 annotation_has_marker(c->annotation, "match_holds"));
    if (ok && name && ct && !held) fprintf(gen->output, " else { %s = (%s){0}; }", name, ct);
    fprintf(gen->output, "\n");
    return ok;
}

/* Branch `br` of an `if` expression of type `vt` into temporary `v`: its
 * constructs first, then its value, coerced as the ternary coerces it. */
static void ctl_if_branch(CodeGenerator* gen, ASTNode* br, Type* vt, const char* v) {
    ctl_linearize(gen, br, 0);
    print_indent(gen);
    fprintf(gen->output, "%s = ", v);
    if (vt->kind == TYPE_SUM && needs_sum_coerce(br, vt)) {
        emit_sum_coerced(gen, br, vt);
    } else if (signed_join_of_unsigned(vt, br->node_type)) {
        fprintf(gen->output, "(%s)(", get_c_type(vt));
        generate_expression(gen, br);
        fprintf(gen->output, ")");
    } else {
        generate_expression(gen, br);
    }
    fprintf(gen->output, ";\n");
}

/* #3574: an `if` expression whose `else if` chain has more than
 * IF_CHAIN_LINKS links (depth_walk marks its first), run ahead of its
 * statement flat:
 *     _ae_ict = 0;
 *     <c1's constructs> if (c1) { <v1's> _ae_icv = v1; _ae_ict = 1; }
 *     if (!_ae_ict) { <c2's> if (c2) { <v2's> _ae_icv = v2; _ae_ict = 1; } }
 *     ...
 *     if (!_ae_ict) { <the else's> _ae_icv = else; }
 * Each condition is evaluated only when none before it held and each value
 * only when its condition did, as the ternaries `c1 ? v1 : c2 ? v2 : ...`
 * evaluate them, at one depth whatever the chain's length: the ternaries
 * nested two brackets a link. */
static int ctl_if_chain(CodeGenerator* gen, ASTNode* e) {
    Type* vt = e->node_type;
    if (!vt || vt->kind == TYPE_VOID || vt->kind == TYPE_UNKNOWN ||
        (vt->kind == TYPE_OPTIONAL && needs_optional_coerce(e, vt)))
        return 0;
    const char* ct = order_c11_type(e);
    if (!ct) return 0;
    const char* v = cg_internf("_ae_icv%d", g_order_counter++);
    const char* taken = cg_internf("_ae_ict%d", g_order_counter++);
    hoist_declare(gen, ct, v);
    hoist_declare(gen, "int", taken);
    print_indent(gen);
    fprintf(gen->output, "%s = (%s){0}; %s = 0;\n", v, ct, taken);
    ASTNode* link = e;
    for (int first = 1; link && link->type == AST_IF_EXPRESSION && link->child_count >= 3;
         link = link->children[2], first = 0) {
        if (!first) {
            print_indent(gen);
            fprintf(gen->output, "if (!%s) {\n", taken);
            gen->indent_level++;
        }
        ctl_linearize(gen, link->children[0], 0);
        print_indent(gen);
        fprintf(gen->output, "if (");
        generate_expression(gen, link->children[0]);
        fprintf(gen->output, ") {\n");
        gen->indent_level++;
        ctl_if_branch(gen, link->children[1], vt, v);
        print_indent(gen);
        fprintf(gen->output, "%s = 1;\n", taken);
        gen->indent_level--;
        print_indent(gen);
        fprintf(gen->output, "}\n");
        if (!first) {
            gen->indent_level--;
            print_indent(gen);
            fprintf(gen->output, "}\n");
        }
    }
    print_indent(gen);
    fprintf(gen->output, "if (!%s) {\n", taken);
    gen->indent_level++;
    ctl_if_branch(gen, link, vt, v);
    gen->indent_level--;
    print_indent(gen);
    fprintf(gen->output, "}\n");
    order_bind(e, v);
    return 1;
}

/* The conditional parts of `e` that hold a construct, run each under the
 * test that selects it: the branches of an `if` expression, the default of
 * `??` and an `or` handler that is an expression. -1 when `e` is none of
 * those, or none of its conditional parts holds one. */
static int ctl_conditional(CodeGenerator* gen, ASTNode* e) {
    if (e->type == AST_IF_EXPRESSION && e->child_count >= 3 &&
        (ctl_contains(gen, e->children[1]) || ctl_contains(gen, e->children[2]))) {
        if (!ctl_linearize(gen, e->children[0], 0)) return 0;
        const char* c = ctl_value_name(gen, e->children[0]);
        if (!c) return 0;
        int ok = 1;
        if (ctl_contains(gen, e->children[1]))
            ok = ctl_guarded(gen, c, e->children[1]);
        if (ok && ctl_contains(gen, e->children[2]))
            ok = ctl_guarded(gen, cg_internf("!%s", c), e->children[2]);
        return ok;
    }
    if (e->type == AST_NULL_COALESCE && e->child_count >= 2 &&
        ctl_contains(gen, e->children[1])) {
        Type* ot = e->children[0] ? e->children[0]->node_type : NULL;
        if (!ot || ot->kind != TYPE_OPTIONAL) return -1;   /* the default is not emitted */
        if (!ctl_linearize(gen, e->children[0], 0)) return 0;
        const char* o = ctl_value_name(gen, e->children[0]);
        if (!o) return 0;
        return ctl_guarded(gen, cg_internf("!%s.has", o), e->children[1]);
    }
    if (e->type == AST_OR_ELSE && e->child_count >= 2 && e->children[1] &&
        e->children[1]->type != AST_BLOCK && ctl_contains(gen, e->children[1])) {
        Type* tup = e->children[0] ? e->children[0]->node_type : NULL;
        if (!tup || tup->kind != TYPE_TUPLE || tup->tuple_count < 2 || !tup->tuple_types[0])
            return 0;
        if (!ctl_linearize(gen, e->children[0], 0)) return 0;
        const char* f = ctl_value_name(gen, e->children[0]);
        if (!f) return 0;
        /* The test the `or` makes: a non-empty error slot. */
        int k = tup->tuple_count - 1;
        return ctl_guarded(gen, cg_internf("%s._%d && aether_string_data((const void*)%s._%d)[0]",
                                           f, k, f, k), e->children[1]);
    }
    return -1;
}

/* Run the constructs in operands `ops` (evaluated in this order) of
 * `parent` (the call or operation they belong to, or NULL for a
 * statement's own list) ahead of the statement, each operand to the left
 * of the last one that holds one evaluated into a temporary first. */
static int ctl_linearize_ops(CodeGenerator* gen, ASTNode* parent, ASTNode** ops, int n) {
    int last = -1;
    for (int i = 0; i < n; i++)
        if (ctl_contains(gen, ops[i])) last = i;
    if (last < 0) return 1;
    /* A construct may leave the function, before what takes the operands
     * already evaluated has run: until the last is written, an exit gives
     * back those that own what they hold. */
    ASTNode** held = last > 0 ? aether_xrealloc(NULL, sizeof(ASTNode*) * (size_t)last) : NULL;
    int nheld = 0;
    int ok = 1;
    for (int i = 0; ok && i < last; i++) {
        int bound = order_bound(ops[i]) || ctl_lookup(ops[i]);
        ok = (!ctl_contains(gen, ops[i]) || ctl_linearize(gen, ops[i], 0)) &&
             ctl_hoist_operand(gen, parent, ops[i]);
        /* ctl_hoist_slice already registered the temporary's release. Its
         * binding may be a take expression, not the temporary itself. */
        if (!ok || bound || order_held(ops[i]) || order_operand_hands_off(gen, parent, ops[i]))
            continue;
        const char* run = ctl_lookup(ops[i]);
        const char* name = run ? run : order_lookup(ops[i]);
        ASTNode* c = name ? push_operand_exit_free(gen, ops[i], name, !run) : NULL;
        if (c) held[nheld++] = c;
    }
    ok = ok && ctl_linearize(gen, ops[last], 0);
    while (nheld > 0) drop_defer(gen, held[--nheld]);
    free(held);
    return ok;
}

int ctl_linearize_list(CodeGenerator* gen, ASTNode** ops, int n) {
    return ctl_linearize_ops(gen, NULL, ops, n);
}

/* Is `e` an `&&` or an `||`, whose right side runs only on its left's
 * say? */
static int ctl_short_circuit(ASTNode* e) {
    return e->type == AST_BINARY_EXPRESSION && e->child_count == 2 && e->value &&
           (strcmp(e->value, "&&") == 0 || strcmp(e->value, "||") == 0);
}

/* Run the constructs `e` holds ahead of the statement, and what it
 * evaluates before them. 1 when every one is bound, 0 when one sits where
 * this does not reach (an argument of a call whose trailing block runs as a
 * value): what was run stays bound, and the rest stays a statement
 * expression.
 * `discarded`: the statement throws `e`'s value away. */
static int ctl_linearize(CodeGenerator* gen, ASTNode* e, int discarded) {
    if (!e || !ctl_contains(gen, e)) return 1;
    if (is_control_construct(gen, e)) {
        /* What the construct evaluates first: the tuple an `or` or a `!`
         * tests, the recipient and fields of a try_send in source order,
         * or a call's arguments. A builder runs its block before its
         * arguments (emit_trailing_call_expression). */
        if (e->type == AST_FUNCTION_CALL && trailing_call_is_builder(gen, e))
            return emit_control_prelude(gen, e, discarded);
        if (e->type == AST_FUNCTION_CALL || e->type == AST_SEND_FIRE_FORGET) {
            OrderOps room;
            order_ops_init(&room, order_operand_room(e));
            int n = order_operands(e, room.ops, room.cap);
            int ran = n <= 0 || ctl_linearize_ops(gen, e, room.ops, n);
            order_ops_free(&room);
            if (!ran) return 0;
        } else if (e->child_count > 0 && !ctl_linearize(gen, e->children[0], 0)) {
            return 0;
        }
        return emit_control_prelude(gen, e, discarded);
    }
    /* #3574: a node held ahead for its depth: what it evaluates first, and
     * the deeper ones it holds, then its value into a temporary. An `if`
     * expression's long `else if` chain, written flat. */
    if (depth_marked(e)) {
        if (e->type == AST_IF_EXPRESSION) return ctl_if_chain(gen, e);
        OrderOps room;
        order_ops_init(&room, order_operand_room(e));
        int n = ctl_operands(gen, e, room.ops, room.cap);
        int ran = n >= 0;
        for (int i = 0; ran && i < e->child_count; i++)
            if (ctl_unreached(gen, e->children[i], room.ops, n)) ran = 0;
        if (ran && !ctl_linearize_ops(gen, e, room.ops, n)) ran = 0;
        order_ops_free(&room);
        return ran && ctl_emit_hoist(gen, e);
    }
    if (ctl_short_circuit(e)) {
        ASTNode* l = e->children[0];
        ASTNode* r = e->children[1];
        if (!ctl_contains(gen, r)) return ctl_linearize(gen, l, 0);
        if (!ctl_linearize(gen, l, 0)) return 0;
        int is_and = strcmp(e->value, "&&") == 0;
        const char* t = cg_internf("_ae_sc%d", g_order_counter++);
        hoist_declare(gen, "int", t);
        print_indent(gen);
        fprintf(gen->output, "%s = !!(", t);
        generate_expression(gen, l);
        fprintf(gen->output, ");\n");
        print_indent(gen);
        fprintf(gen->output, "if (%s%s) {\n", is_and ? "" : "!", t);
        int ok = ctl_linearize(gen, r, 0);
        print_indent(gen);
        fprintf(gen->output, "%s = !!(", t);
        generate_expression(gen, r);
        fprintf(gen->output, ");\n");
        print_indent(gen);
        fprintf(gen->output, "}\n");
        order_bind(e, t);
        return ok;
    }
    int cond = ctl_conditional(gen, e);
    if (cond >= 0) return cond;
    OrderOps room;
    order_ops_init(&room, order_operand_room(e));
    int n = ctl_operands(gen, e, room.ops, room.cap);
    int ran = n >= 0;
    for (int i = 0; ran && i < e->child_count; i++)
        if (ctl_unreached(gen, e->children[i], room.ops, n)) ran = 0;
    if (ran && !ctl_linearize_ops(gen, e, room.ops, n)) ran = 0;
    order_ops_free(&room);
    if (!ran) return 0;
    /* A call with a trailing block whose arguments kept it from running
     * ahead (is_control_value: their order needed a wrap) may now, with
     * them evaluated. Not a builder's, whose block runs before them. */
    if (e->type == AST_FUNCTION_CALL && !trailing_call_is_builder(gen, e) &&
        is_control_construct(gen, e))
        return emit_control_prelude(gen, e, discarded);
    return 1;
}

int ctl_linearize_value(CodeGenerator* gen, ASTNode* e, int discarded) {
    return hoist_ready(gen) ? ctl_linearize(gen, e, discarded) : 0;
}

/* The arguments of builder call `call`, which it evaluates after the
 * builder's block, the call written as a value (emit_trailing_call_expression)
 * or run by its statement (emit_builder_args_prelude): when one holds a
 * construct that runs statements, or their order matters
 * (order_hoist_set), each is evaluated ahead of the call, left to right,
 * its constructs first, and all but the last into a temporary. The two
 * forms evaluate them the same way: the block, then the arguments left to
 * right. */
void ctl_builder_args(CodeGenerator* gen, ASTNode* call, const char* cfg) {
    if (!hoist_ready(gen)) return;
    OrderOps room;
    order_ops_init(&room, order_operand_room(call));
    ASTNode** ops = room.ops;
    int n = order_operands(call, ops, room.cap);
    int last = -1;   /* the last argument that holds a construct */
    for (int i = 0; i < n; i++)
        if (ctl_contains(gen, ops[i])) last = i;
    int need = last >= 0 || (n >= 2 && order_hoist_set(gen, ops, n, room.hoist));
    /* A construct may leave the function before the builder has run: until
     * the last one has, an exit gives back the config and the arguments
     * already evaluated (ctl_linearize_ops). */
    ASTNode** held = aether_xrealloc(NULL, sizeof(ASTNode*) * (size_t)(n + 1));
    int nheld = 0;
    if (last >= 0) held[nheld++] = push_builder_config_hold(gen, call, cfg);
    for (int i = 0; need && i < n; i++) {
        int bound = order_bound(ops[i]) || ctl_lookup(ops[i]);
        if (ctl_contains(gen, ops[i]) && !ctl_linearize(gen, ops[i], 0)) break;
        if (i < n - 1 && !ctl_hoist(gen, ops[i])) break;
        if (i >= last || bound || order_held(ops[i])) continue;
        const char* run = ctl_lookup(ops[i]);
        const char* name = run ? run : order_lookup(ops[i]);
        if (name) held[nheld++] = push_operand_exit_free(gen, ops[i], name, !run);
    }
    while (nheld > 0) drop_defer(gen, held[--nheld]);
    free(held);
    order_ops_free(&room);
}

/* `call(args) { block }` where the value is used inside an expression:
 * `return build() { ... }`, `f(build() { ... })`. A declaration, an
 * assignment and an expression statement run the block themselves
 * (generate_statement marks that call); anywhere else the block was
 * skipped with the argument loop's DSL test and silently dropped. Lowered
 * here to a statement expression that runs it the way those statements
 * do: a builder's block configures it before the call; any other call's
 * value is the block's context. Run ahead of its statement instead where
 * it can be (emit_control_prelude, #2765, #2798).
 * Returns 0 when there is no such block. */
static int g_trailing_tmp = 0;
static Type* fresh_composite_arg_type(CodeGenerator* gen, ASTNode* arg, Type* t);
static void emit_composite_arg_temp(CodeGenerator* gen, ASTNode* arg, Type* t);
static int array_literal_arg_temp(CodeGenerator* gen, ASTNode* arg);

/* A closure (an `_AeClosure` value) given to a `ptr` parameter, boxed. A
 * parameter that holds it past the call (`keeps`: `@keep`, `@into`, an
 * extern's `@retain`) is given a heap box holding a reference of its own;
 * any other reads the box only during the call, so it gets one on this
 * stack frame (a compound literal of the enclosing block, #2523) and the
 * closure's env stays its owner's. */
static void emit_closure_box_argument(CodeGenerator* gen, ASTNode* arg, int keeps) {
    if (keeps) {
        fprintf(gen->output, "_aether_box_closure(");
        emit_closure_take(gen, arg);
    } else {
        fprintf(gen->output, "_aether_box_closure_in(&(_AeClosureBox){ .tag = 0 }, ");
        generate_expression(gen, arg);
    }
    fprintf(gen->output, ")");
}

static void emit_closure_argument(CodeGenerator* gen, ASTNode* arg, Type* pt);

/* #3035: argument `pi` of a call through a value of function type `ft` (a
 * closure's own, or the variable's), for its parameter of type `pt`. A
 * closure given to a `ptr` parameter is boxed as a direct call boxes it,
 * held past the call where `ft` says the parameter keeps it or hands it to
 * the result (#2980); it reached C as the `_AeClosure` itself. */
static void emit_value_call_argument(CodeGenerator* gen, ASTNode* arg, Type* pt, Type* ft, int pi) {
    if (pt && pt->kind == TYPE_PTR && arg && arg->node_type &&
        arg->node_type->kind == TYPE_FUNCTION && !arg->node_type->is_fnptr) {
        emit_closure_box_argument(gen, arg,
                                  ft && ft->kind == TYPE_FUNCTION &&
                                      fn_type_param_mode(ft, pi) != FN_MODE_BORROWED);
        return;
    }
    emit_closure_argument(gen, arg, pt);
}

/* An argument of `call(f, ...)` for the closure's parameter of type `pt`,
 * coerced as a direct call's argument is: a bare value or `none` into an
 * optional parameter, a variant into a sum parameter (#2840); else as it is,
 * a fixed-size array copied for a `T[N]` parameter (#2723). #3003: a fresh
 * owning optional, tuple or array literal is a temporary of the statement,
 * dropped when it is done, as a direct call's argument is (R3: the callee
 * borrows it): a tuple literal holding a fresh string leaked it. */
static void emit_closure_argument(CodeGenerator* gen, ASTNode* arg, Type* pt) {
    Type* fresh_t = fresh_composite_arg_type(gen, arg, pt);
    if (fresh_t) {
        emit_composite_arg_temp(gen, arg, fresh_t);
        return;
    }
    if (array_literal_arg_temp(gen, arg)) return;
    if (pt && pt->kind == TYPE_OPTIONAL && needs_optional_coerce(arg, pt)) {
        emit_optional_coerced(gen, arg, pt);
        return;
    }
    if (pt && pt->kind == TYPE_SUM && needs_sum_coerce(arg, pt)) {
        emit_sum_coerced(gen, arg, pt);
        return;
    }
    generate_sized_array_argument(gen, arg, pt);
}

/* ---- #2847: a call through an erased `fn` ------------------------------
 *
 * A bare `fn` carries no parameter types, so `call(f, 5)` passes the 5 as
 * the int it is, through a function type built from the arguments. A
 * closure whose parameter is an `int?`, a `Shape` given a Circle, or a
 * `float` given an int, then read its argument from the wrong place: an
 * `int?` saw 0 for 5, a sum's optional crashed. The closure value does
 * carry its parameter types, in the function its `.fn` points at: every
 * closure literal of the program and every function used as a value has
 * one known here. So the call compares `.fn` with each of them whose
 * parameters take these arguments only coerced by the assignment rules,
 * never narrowed (wrapped into an optional or a sum, a number widened), and
 * calls a match through its own signature with the arguments coerced, as a
 * call to the literal is (#2840), a widening spelled as a cast. Any other
 * closure, C's among them, is called as before. */

/* A number's place in the widening order, -1 for anything else: a value
 * converts to a number of the same or a later place without narrowing (an
 * int to a long or a float, an f32 to a float), never back. */
static int erased_number_rank(TypeKind k) {
    switch (k) {
        case TYPE_BYTE: case TYPE_UINT8: return 0;
        case TYPE_UINT16: return 1;
        case TYPE_INT: case TYPE_UINT32: case TYPE_ENUM: return 2;
        case TYPE_INT64: case TYPE_UINT64: return 3;
        case TYPE_FLOAT32: return 4;
        case TYPE_FLOAT: return 5;
        case TYPE_LONGDOUBLE: return 6;
        default: return -1;
    }
}

/* How an argument of type `a` reaches a parameter of type `p` by the
 * assignment rules, never narrowing: 0 as it is (the same C type, or a type
 * not known), 1 only coerced (wrapped into an optional or a sum, a number
 * widened), -1 not at all. A closure whose parameter takes an argument
 * only by narrowing it (a float into an int) is no target of the call. */
static int erased_arg_fit(Type* a, Type* p) {
    if (!a || !p || a->kind == TYPE_UNKNOWN || p->kind == TYPE_UNKNOWN) return 0;
    if (strcmp(cg_intern(get_c_type(a)), cg_intern(get_c_type(p))) == 0) return 0;
    /* An array into a slice parameter is a view of it, which carries its
     * length; passed as it is, it went as its address alone. */
    if (type_is_sized_array(a) && a->array_size > 0 && type_is_slice(p))
        return a->element_type && p->element_type &&
               erased_arg_fit(a->element_type, p->element_type) == 0 ? 1 : -1;
    if (p->kind == TYPE_OPTIONAL && a->kind != TYPE_OPTIONAL && p->element_type)
        return erased_arg_fit(a, p->element_type) < 0 ? -1 : 1;
    if (p->kind == TYPE_SUM && a->kind == TYPE_STRUCT && a->struct_name) {
        for (int i = 0; p->tuple_types && i < p->tuple_count; i++)
            if (p->tuple_types[i] && p->tuple_types[i]->struct_name &&
                strcmp(p->tuple_types[i]->struct_name, a->struct_name) == 0)
                return 1;
        return -1;
    }
    int ra = erased_number_rank(a->kind), rp = erased_number_rank(p->kind);
    if (ra >= 0 && rp >= ra) return 1;
    return -1;
}

/* An argument for the parameter of type `p` it reaches only coerced
 * (erased_arg_fit 1): a number widened by an explicit cast, also as an
 * optional's value, so no C compiler warns of the conversion; a wrap into
 * an optional or a sum as a call to the literal makes it. */
static void erased_emit_arg(CodeGenerator* gen, ASTNode* arg, Type* p) {
    Type* a = arg ? arg->node_type : NULL;
    if (a && type_is_sized_array(a) && type_is_slice(p)) {
        fprintf(gen->output, "%s(void*)(", slice_over_storage(gen, arg));
        if (!array_literal_arg_temp(gen, arg)) {
            if (arg->type == AST_ARRAY_LITERAL)
                fprintf(gen->output, "(%s[])", get_c_type(a->element_type));
            generate_expression(gen, arg);
        }
        fprintf(gen->output, "), %d))", a->array_size);
        return;
    }
    if (a && erased_number_rank(a->kind) >= 0 && erased_number_rank(p->kind) >= 0) {
        fprintf(gen->output, "(%s)(", get_c_type(p));
        generate_expression(gen, arg);
        fprintf(gen->output, ")");
        return;
    }
    Type* in = p->kind == TYPE_OPTIONAL ? p->element_type : NULL;
    if (a && in && erased_number_rank(a->kind) >= 0 && erased_number_rank(in->kind) >= 0 &&
        strcmp(cg_intern(get_c_type(a)), cg_intern(get_c_type(in))) != 0) {
        fprintf(gen->output, "(%s){ .has = 1, .val = (%s)(", get_c_type(p), get_c_type(in));
        generate_expression(gen, arg);
        fprintf(gen->output, ") }");
        return;
    }
    emit_closure_argument(gen, arg, p);
}

/* The arguments of `call(f, args...)`, the trailing DSL block left out. */
static int erased_call_args(ASTNode* call, ASTNode** out, int cap) {
    int n = 0;
    for (int i = 1; i < call->child_count; i++) {
        ASTNode* a = call->children[i];
        if (a && a->type == AST_CLOSURE && a->value && strcmp(a->value, "trailing") == 0) continue;
        if (n >= cap) return -1;
        out[n++] = a;
    }
    return n;
}

/* One target the erased call may reach: its C function `sym`, parameter
 * types `ps` and C result `rc`. When the call's arguments reach it only
 * coerced, or the call discards a result of another C type than `ret`,
 * writes `((f.fn == sym) ? <its call> : ` and returns 1. A call
 * whose value is not used (`is_void`) takes any result, each branch cast
 * to void; one whose value is used, only the C type it reads. */
static int erased_dispatch_branch_in(CodeGenerator* gen, ASTNode* call, ASTNode* f,
                                     const char* ret, int is_void, const char* sym, Type** ps,
                                     int np, const char* rc, ASTNode** args, int na) {
    if (na < 0 || na != np || !rc) return 0;
    if (!is_void && strcmp(rc, ret) != 0) return 0;
    int coerced = 0;
    for (int i = 0; i < na; i++) {
        /* A `T[N]` parameter is declared as its own array, which no cast
         * below spells. */
        if (is_sized_array_param(ps[i])) return 0;
        int fit = erased_arg_fit(args[i] ? args[i]->node_type : NULL, ps[i]);
        if (fit < 0) return 0;
        if (fit > 0) coerced = 1;
    }
    /* A call whose value nobody reads is emitted through an `int` result
     * (the erased default); a target with another C result, a closure with
     * no result above all, gets its own branch so it is called through its
     * own function type (clang's -fsanitize=function stops on the other). */
    if (!coerced && !(is_void && strcmp(rc, ret) != 0)) return 0;
    fprintf(gen->output, "((");   /* the second closes the test; the first, after the plain call */
    generate_expression(gen, f);
    fprintf(gen->output, ".fn == (void(*)(void))%s) ? %s((%s(*)(void*", sym,
            is_void ? "(void)" : "", rc);
    for (int i = 0; i < np; i++) fprintf(gen->output, ", %s", get_c_type(ps[i]));
    fprintf(gen->output, "))");
    generate_expression(gen, f);
    fprintf(gen->output, ".fn)(");
    generate_expression(gen, f);
    fprintf(gen->output, ".env");
    for (int i = 0; i < na; i++) {
        fprintf(gen->output, ", ");
        if (erased_arg_fit(args[i] ? args[i]->node_type : NULL, ps[i]) > 0)
            erased_emit_arg(gen, args[i], ps[i]);
        else
            emit_closure_argument(gen, args[i], ps[i]);
    }
    fprintf(gen->output, ") : ");
    return 1;
}

/* Every argument and parameter, however many (#3574): 16 slots left a
 * target of more parameters undispatched, so its arguments reached it
 * uncoerced (an int read as a float). */
static int erased_dispatch_branch(CodeGenerator* gen, ASTNode* call, ASTNode* f,
                                  const char* ret, int is_void, const char* sym, Type** ps,
                                  int np, const char* rc) {
    ASTNode** args = (ASTNode**)aether_xrealloc(
        NULL, sizeof(ASTNode*) * (size_t)(call->child_count > 0 ? call->child_count : 1));
    int na = erased_call_args(call, args, call->child_count);
    int opened = erased_dispatch_branch_in(gen, call, f, ret, is_void, sym, ps, np, rc, args, na);
    free(args);
    return opened;
}

static const char* resolve_closure_return_type(CodeGenerator* gen, int ci);

/* The branches of the erased call `call` for every closure literal and
 * function value of the program it may reach only with its arguments
 * coerced, each opening a `?:`; returns how many, which the caller closes
 * after the plain call. `f` is read once per branch, so only a name, a
 * field of one, or the temporary a closure the call owns was taken into
 * (`call(make(), ...)`) is dispatched on. */
static int emit_erased_call_dispatch(CodeGenerator* gen, ASTNode* call, ASTNode* f,
                                     const char* ret, int is_void) {
    ASTNode* base = f;
    while (base && base->type == AST_MEMBER_ACCESS && base->child_count > 0) base = base->children[0];
    if (!arg_drain_lookup(f) && (!base || base->type != AST_IDENTIFIER)) return 0;
    int n = 0;
    Type** ps = NULL;
    int ps_cap = 0;
    for (int cj = 0; cj < gen->closure_count; cj++) {
        ASTNode* lit = gen->closures[cj].closure_node;
        if (!lit || lit->type != AST_CLOSURE) continue;
        if (lit->child_count > ps_cap) {
            ps_cap = lit->child_count;
            ps = (Type**)aether_xrealloc(ps, sizeof(Type*) * (size_t)ps_cap);
        }
        int np = 0;
        for (int k = 0; k < lit->child_count; k++) {
            ASTNode* p = lit->children[k];
            if (!p || p->type != AST_CLOSURE_PARAM) continue;
            ps[np++] = p->node_type;
        }
        const char* sym = cg_internf("_closure_fn_%d", gen->closures[cj].id);
        n += erased_dispatch_branch(gen, call, f, ret, is_void, sym, ps, np,
                                    cg_intern(resolve_closure_return_type(gen, cj)));
    }
    for (int a = 0; gen->program && a < gen->bare_fn_adapter_declared; a++) {
        const char* name = gen->bare_fn_adapter_names[a];
        ASTNode* fdef = find_function_definition_by_name(gen->program, name);
        if (!fdef) continue;
        int np = fn_param_count(fdef);
        if (np > ps_cap) {
            ps_cap = np;
            ps = (Type**)aether_xrealloc(ps, sizeof(Type*) * (size_t)ps_cap);
        }
        for (int k = 0; k < np; k++) ps[k] = fn_param_type_at(gen, fdef, k);
        Type* rt = fn_result_type(gen, fdef);
        n += erased_dispatch_branch(gen, call, f, ret, is_void,
                                    cg_internf("_aether_bare_adapter_%s", name), ps, np,
                                    cg_intern(rt ? get_c_type(rt) : "void"));
    }
    free(ps);
    return n;
}

/* The builder call emit_builder_call is emitting, and the C name of the
 * config its block filled: the call's last argument, `(void*)0` for any
 * other builder call. */
static ASTNode* g_builder_cfg_call = NULL;
static const char* g_builder_cfg_var = NULL;

/* `call`, a builder call with a trailing block, as `fn(args..., cfg)`:
 * through the ordinary call emitter, so its arguments get what any call's
 * do (a fresh string freed after the call, a field handed over, the order
 * wrapper), with `cfg` for the config the block filled. Its arguments were
 * evaluated ahead, after the block, where they had to be
 * (ctl_builder_args). Emitted by hand before, the call left every fresh
 * argument to leak. */
void emit_builder_call(CodeGenerator* gen, ASTNode* call, const char* cfg) {
    BuilderCfg saved = builder_cfg_begin(gen, call, cfg);
    generate_expression(gen, call);
    builder_cfg_end(gen, saved);
}

/* From here to builder_cfg_end, `call` is emitted as the plain call with
 * `cfg` (a statement's own emitter generating its value as it would any
 * call's). */
BuilderCfg builder_cfg_begin(CodeGenerator* gen, ASTNode* call, const char* cfg) {
    BuilderCfg saved = { gen->trailing_stmt_call, g_builder_cfg_call, g_builder_cfg_var };
    gen->trailing_stmt_call = call;      /* the call alone, its block run */
    g_builder_cfg_call = call;
    g_builder_cfg_var = cfg;
    return saved;
}

void builder_cfg_end(CodeGenerator* gen, BuilderCfg saved) {
    gen->trailing_stmt_call = saved.trailing_stmt_call;
    g_builder_cfg_call = saved.call;
    g_builder_cfg_var = saved.var;
}

/* Is `call` the builder call emit_builder_call is emitting, its block run
 * and its config in hand? Its statement then emits it as a plain call. */
int builder_call_configured(ASTNode* call) {
    return call && call == g_builder_cfg_call;
}

static int emit_trailing_call_expression(CodeGenerator* gen, ASTNode* call) {
    ASTNode* block = trailing_dsl_block(gen, call);
    /* An empty block runs nothing and configures nothing: the plain call,
     * as before (and a builder's config factory is not needed for it). */
    if (!block || block->child_count == 0) return 0;
    /* #2765: run ahead of the statement (emit_control_prelude): statements,
     * the value left in a temporary the statement reads. */
    const char* done = ctl_lookup(call);
    if (done) {
        fprintf(gen->output, "%s", done);
        return 1;
    }
    int as_stmts = g_ctl_emitting == call;
    int n = g_trailing_tmp++;
    if (call->value && is_builder_func_reg(gen, call->value)) {
        if (as_stmts) {
            hoist_declare(gen, "void*", cg_internf("_ae_tcfg%d", n));
            hoist_declare(gen, trailing_call_c_type(gen, call), cg_internf("_ae_tcr%d", n));
            print_indent(gen);
            fprintf(gen->output, "_ae_tcfg%d = (void*)(intptr_t)%s(); _aether_ctx_push(_ae_tcfg%d);\n",
                    n, get_builder_factory(gen, call->value), n);
        } else {
            fprintf(gen->output, "({ void* _ae_tcfg%d = (void*)(intptr_t)%s(); _aether_ctx_push(_ae_tcfg%d);\n",
                    n, get_builder_factory(gen, call->value), n);
        }
        emit_builder_block_body(gen, block, cg_internf("_ae_tcfg%d", n), call->value);
        if (as_stmts) {
            /* #2798: the arguments, which the call evaluates after the
             * block, left to right as the statement form does. */
            ctl_builder_args(gen, call, cg_internf("_ae_tcfg%d", n));
            print_indent(gen);
            fprintf(gen->output, "_ae_tcr%d = ", n);
        }
        emit_builder_call(gen, call, cg_internf("_ae_tcfg%d", n));
        fprintf(gen->output, "%s", as_stmts ? ";\n" : "; })");
        if (as_stmts) ctl_bind(call, cg_internf("_ae_tcr%d", n));
        return 1;
    }
    ASTNode* saved = gen->trailing_stmt_call;
    if (as_stmts) {
        hoist_declare(gen, trailing_call_c_type(gen, call), cg_internf("_ae_tcv%d", n));
        print_indent(gen);
        fprintf(gen->output, "_ae_tcv%d = ", n);
    } else {
        fprintf(gen->output, "({ __auto_type _ae_tcv%d = ", n);
    }
    gen->trailing_stmt_call = call;      /* the plain call, block skipped */
    generate_expression(gen, call);
    gen->trailing_stmt_call = saved;
    if (call_value_is_context(gen, call))
        fprintf(gen->output, "; _aether_ctx_push((void*)(intptr_t)_ae_tcv%d);\n", n);
    else
        fprintf(gen->output, "; _aether_ctx_push((void*)0);\n");
    emit_trailing_block_body(gen, block);
    if (as_stmts) ctl_bind(call, cg_internf("_ae_tcv%d", n));
    else fprintf(gen->output, "_ae_tcv%d; })", n);
    return 1;
}

/* Calls whose owning-struct result is a temporary of the expression
 * statement being emitted (stmt_struct_temps_begin, codegen_stmt.c): each is
 * emitted as `(<temp> = <call>)`, and the statement destroys the temp once it
 * is done. */
static ASTNode** g_stmt_temp_nodes = NULL;
static const char** g_stmt_temp_names = NULL;
static int g_stmt_temp_count = 0;
static const ASTNode* g_stmt_temp_wrapping = NULL;
static const ASTNode* g_view_copy_wrapping = NULL;   /* #2619 */

/* Is a call to `fn` the runtime free `sym`, by name or `@extern` alias? */
static int cfree_sym_is(CodeGenerator* gen, const char* fn, const char* sym) {
    const char* got = consuming_free_symbol(gen, fn);
    return got && strcmp(got, sym) == 0;
}

void stmt_struct_temps_set(ASTNode** nodes, const char** names, int count) {
    g_stmt_temp_nodes = nodes;
    g_stmt_temp_names = names;
    g_stmt_temp_count = count;
}

/* The temporaries in force, so a statement emitted inside another one's
 * value (an `or` handler's, a closure body's) can put them back when it is
 * done rather than clearing them under the outer statement (#2582). */
void stmt_struct_temps_get(ASTNode*** nodes, const char*** names, int* count) {
    *nodes = g_stmt_temp_nodes;
    *names = g_stmt_temp_names;
    *count = g_stmt_temp_count;
}

/* The temporary holding call `expr`'s struct result in the statement being
 * emitted, or NULL. */
const char* stmt_struct_temp_of(const ASTNode* expr) {
    for (int i = 0; expr && i < g_stmt_temp_count; i++) {
        if (g_stmt_temp_nodes[i] == expr) return g_stmt_temp_names[i];
    }
    return NULL;
}

/* The struct literal being emitted that a slot takes, which destroys what
 * its fields hold with it. A literal a call only borrows is not destroyed so,
 * and a struct a call gives a field of it stays the statement's. */
static const ASTNode* g_owned_literal = NULL;

int operand_evaluated_ahead(ASTNode* e) { return order_bound(e); }

/* The statement's temporaries that hold what the fields of literal `e` do,
 * each emptied: the structs calls gave them, in a literal inside it too. */
static void disown_literal_temps(CodeGenerator* gen, ASTNode* e) {
    for (int i = 0; i < e->child_count; i++) {
        ASTNode* fi = e->children[i];
        ASTNode* fv = fi && fi->type == AST_ASSIGNMENT && fi->child_count > 0 ? fi->children[0] : NULL;
        if (!fv) continue;
        if (fv->type == AST_STRUCT_LITERAL) disown_literal_temps(gen, fv);
        const char* sname = struct_value_handed_over(fv) ? struct_owning_strings(gen, fv->node_type) : NULL;
        const char* temp = sname ? stmt_struct_temp_of(fv) : NULL;
        if (temp) fprintf(gen->output, "(void)_aether_move_%s(&%s), ", sname, temp);
    }
}

/* Struct literal `e` as the value of a slot that owns it (emit_struct_take):
 * a struct a call gives one of its fields is taken by the field. A literal
 * evaluated ahead, into a temporary that keeps the order of its statement's
 * operands, was written before its slot was known, so what its fields hold
 * is still the statement's: the slot takes it from there as it reads the
 * temporary. It was released by both. */
void generate_owned_struct_literal(CodeGenerator* gen, ASTNode* e) {
    if (order_bound(e)) {
        fprintf(gen->output, "(");
        disown_literal_temps(gen, e);
        generate_expression(gen, e);
        fprintf(gen->output, ")");
        return;
    }
    const ASTNode* saved = g_owned_literal;
    g_owned_literal = e;
    generate_expression(gen, e);
    g_owned_literal = saved;
}

/* #2369: is `call` a call of C's malloc, under any Aether name bound to it
 * (`extern malloc(n)`, `@extern("malloc") m(n)`)? */
static int call_is_c_malloc(CodeGenerator* gen, ASTNode* call) {
    if (!call->value || call->child_count != 1 || !call->children[0] ||
        !is_extern_func(gen, call->value)) return 0;
    const char* sym = lookup_extern_c_name(gen, call->value);
    return sym && strcmp(sym, "malloc") == 0;
}

/* The owning optional, tuple, sum or string sequence parameter type `t`
 * when argument `arg` passes it a value nothing holds (a call's result, a
 * literal, a fresh string wrapped); NULL for a place, which the callee
 * borrows as it is, and for a sequence a call lends (`string.seq_tail`). */
static Type* fresh_composite_arg_type(CodeGenerator* gen, ASTNode* arg, Type* t) {
    if (!t || (!own_value_composite(gen, t) && !is_string_seq_ptr_type(t)) ||
        !own_type_owns(gen, t))
        return NULL;
    if (!arg || arg->type == AST_NONE_LITERAL || !hoist_ready(gen)) return NULL;
    if (t->kind == TYPE_PTR) return seq_value_is_fresh(gen, arg) ? t : NULL;
    /* `o!` reads the place `o`'s value. */
    ASTNode* place = arg->type == AST_TUPLE_UNWRAP && arg->child_count > 0 ? arg->children[0] : arg;
    if (place && (place->type == AST_IDENTIFIER || place->type == AST_MEMBER_ACCESS ||
                  place->type == AST_ARRAY_ACCESS)) return NULL;
    return t;
}

/* An array literal passed as an argument is a temporary of the statement,
 * as a call's array result is: filled, each element taken (a variant
 * wrapped as its sum, #3071), and dropped when its block is done if it
 * owns. C has no array value to pass otherwise: one of plain elements was
 * emitted as a bare `{3, 4}`, which C refused (#3071). So is an `if` giving
 * arrays (#3006): the temporary is filled from the branch taken. */
static int array_literal_arg_temp(CodeGenerator* gen, ASTNode* arg) {
    int branches = if_takes_by_branch(arg);
    if ((arg->type != AST_ARRAY_LITERAL && !branches) || !type_is_sized_array(arg->node_type) ||
        !hoist_ready(gen)) return 0;
    Type* at = arg->node_type;
    int owns = own_type_owns(gen, at);
    static int alt_seq = 0;
    const char* t = cg_internf("_ae_alt%d", alt_seq++);
    hoist_append_text(gen, cg_internf("%s = {0}; ", c_member_decl(at, t)));
    fprintf(gen->output, "(");
    if (owns)
        fprintf(gen->output, "aether_unwind_track((const void*)%s, %s), %s(%s), ", t,
                own_fn(gen, at, "drop_unwind"), own_fn(gen, at, "drop"), t);
    emit_array_fill(gen, t, arg, at);
    fprintf(gen->output, ", %s)", t);
    if (owns) push_own_drop_carrier(gen, t, at, 0, 0);
    return 1;
}

/* #4294: does writing `e`, an element of an array literal, make a value the
 * literal is then the only holder of, or one it takes a reference to
 * (`held`)? A constant holds nothing, and what a place holds is the place's. */
static int element_makes_value(const ASTNode* e, int held) {
    if (!e) return 0;
    switch (e->type) {
        case AST_LITERAL: case AST_NULL_LITERAL: case AST_NONE_LITERAL:
            return 0;
        case AST_IDENTIFIER: case AST_MEMBER_ACCESS: case AST_ARRAY_ACCESS:
            return held;
        case AST_STRUCT_LITERAL: case AST_TUPLE_LITERAL: case AST_ARRAY_LITERAL:
        case AST_SLICE_FROM_ARRAY: case AST_ASSIGNMENT: case AST_FIELD_INIT:
            for (int i = 0; i < e->child_count; i++)
                if (element_makes_value(e->children[i], held)) return 1;
            return 0;
        default:
            return 1;
    }
}

/* #4294: the array literal `lit` as a slice of `elem` in a counted buffer,
 * which holds what its elements do. `e`, the slice in the tree, is marked by
 * slice ownership when a place takes it (`slice_given`): the place then holds
 * the buffer. Read where it stands, it is a temporary its block gives back.
 * Returns 0 for a literal that stays on the frame (emit_frame_literal): one
 * whose elements hold nothing, unless its place may outlive the block
 * (`slice_counted`). As a compound literal, `f([name(i)])` left the fresh
 * string to nobody, and `rows.push([i])` in a loop pushed one storage each
 * time round. */
static int emit_counted_literal(CodeGenerator* gen, const ASTNode* e, ASTNode* lit, Type* elem) {
    if (!lit || lit->type != AST_ARRAY_LITERAL || lit->child_count < 1 || !elem) return 0;
    int given = e && annotation_has_marker(e->annotation, "slice_given");
    int counted = e && annotation_has_marker(e->annotation, "slice_counted");
    if (!counted && !(own_part_owns(gen, elem) && element_makes_value(lit, given))) return 0;
    const char* ct = get_c_type(elem);
    if (!own_part_owns(gen, elem)) {
        /* Numbers and the like: written as the compound literal, copied. */
        fprintf(gen->output, "aether_slice_of(");
        if (e && e == g_literal_store) {
            fprintf(gen->output, "(AetherSlice*)&(");
            emit_slice_place(gen, g_literal_place);
            fprintf(gen->output, ")");
        } else {
            fprintf(gen->output, "NULL");
        }
        fprintf(gen->output, ", (const void*)(%s[])", ct);
        generate_expression(gen, lit);
        fprintf(gen->output, ", %d, sizeof(%s))", lit->child_count, ct);
        return 1;
    }
    Type* at = create_array_type(clone_type(elem), lit->child_count);
    Type* st = create_array_type(clone_type(elem), -1);
    if (hoist_ready(gen)) {
        static int seq = 0;
        const char* t = cg_internf("_ae_lit%d", seq++);
        hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", t, t));
        fprintf(gen->output, "((void)(");
        emit_slice_temp_set_open(gen, t);
        fprintf(gen->output, "aether_slice_alloc(%d, sizeof(%s), %s)", lit->child_count, ct,
                own_slice_ops(gen, st));
        emit_slice_temp_set_close(gen, t);
        fprintf(gen->output, "), ");
        emit_array_fill(gen, cg_internf("((%s*)%s.ptr)", ct, t), lit, at);
        if (given) fprintf(gen->output, ", aether_slice_take(&%s))", t);
        else fprintf(gen->output, ", %s)", t);
        push_scoped_slice_free(gen, t);
    } else {
        fprintf(gen->output, "aether_slice_keep(aether_slice_in_frame(aether_slice_make((void*)((%s[])",
                ct);
        generate_expression(gen, lit);
        fprintf(gen->output, "), %d)), sizeof(%s), %s, NULL)", lit->child_count, ct, own_slice_ops(gen, st));
    }
    free_type(at);
    free_type(st);
    return 1;
}

/* #4294: the elements of the array literal `lit`, `n` of the C type `ct`, in
 * storage of the block the statement stands in: declared ahead of the
 * statement, as its temporaries are. A C compound literal lasts only to the
 * end of the braces it is written in, and a statement may be written within
 * braces of its own (the store of an optional gives back what it held, a
 * sequence is a statement expression), where the slice then viewed storage
 * that was gone. With no statement to declare ahead of (a module-level
 * initializer) it is the compound literal. */
static void emit_frame_literal(CodeGenerator* gen, ASTNode* lit, const char* ct, int n) {
    if (!hoist_ready(gen) || n < lit->child_count) {
        fprintf(gen->output, "(%s[])", ct);
        generate_expression(gen, lit);
        return;
    }
    static int seq = 0;
    const char* t = cg_internf("_ae_fl%d", seq++);
    hoist_append_text(gen, cg_internf("%s %s[%d]; ", ct, t, n));
    frame_literal_named(lit, t);
    /* The compound literal in brackets of its own: a C library may define
     * memcpy as a function-like macro (FreeBSD's <ssp/string.h> does), and
     * the commas between the elements would split its arguments. */
    fprintf(gen->output, "memcpy(%s, ((%s[%d])", t, ct, n);
    generate_expression(gen, lit);
    fprintf(gen->output, "), sizeof(%s))", t);
}

/* R3: the caller owns what it passes. A fresh optional or tuple argument is
 * a temporary of the statement, as an array literal is: taken, journaled,
 * and dropped when its block is done. */
static void emit_composite_arg_temp(CodeGenerator* gen, ASTNode* arg, Type* t) {
    static int cat_seq = 0;
    const char* tv = cg_internf("_ae_cat%d", cat_seq++);
    hoist_append_text(gen, cg_internf("%s %s = {0}; ", get_c_type(t), tv));
    if (t->kind == TYPE_PTR)
        fprintf(gen->output, "(aether_unwind_track((const void*)&%s, _aether_seq_drop_unwind), "
                             "string_seq_free(%s), %s = ", tv, tv, tv);
    else
        fprintf(gen->output, "(aether_unwind_track((const void*)&%s, %s), %s(&%s), %s = ", tv,
                own_fn(gen, t, "drop_unwind"), own_fn(gen, t, "drop"), tv, tv);
    emit_composite_take(gen, arg, t);
    fprintf(gen->output, ", %s)", tv);
    push_own_drop_carrier(gen, tv, t, 0, 0);
}

/* #2799: a number literal, or one negated (`-1.0`); `*zero` says whether it
 * is zero. */
static int number_literal(const ASTNode* n, int* zero) {
    if (n && n->type == AST_UNARY_EXPRESSION && n->value && strcmp(n->value, "-") == 0 &&
        n->child_count == 1)
        n = n->children[0];
    if (!n || n->type != AST_LITERAL || !n->value || !n->node_type ||
        (n->node_type->kind != TYPE_INT && n->node_type->kind != TYPE_FLOAT &&
         n->node_type->kind != TYPE_INT64) ||
        !(isdigit((unsigned char)n->value[0]) || n->value[0] == '.'))
        return 0;
    if (zero) *zero = strtod(n->value, NULL) == 0.0;
    return 1;
}

/* `1.0 / 0.0`: a float division of a number literal by a zero one, which is
 * IEEE infinity or NaN (see _AE_FDIV0 in the prelude). */
static int is_literal_float_div_by_zero(const ASTNode* e) {
    if (!e || e->type != AST_BINARY_EXPRESSION || !e->value || strcmp(e->value, "/") != 0 ||
        e->child_count < 2) return 0;
    int lz = 0, rz = 0;
    if (!number_literal(e->children[0], &lz) || !number_literal(e->children[1], &rz) || !rz)
        return 0;
    const Type* lt = e->children[0]->node_type;
    const Type* rt = e->children[1]->node_type;
    return (lt && lt->kind == TYPE_FLOAT) || (rt && rt->kind == TYPE_FLOAT);
}

/* #3524: integer `/`, `%`, `<<` and `>>`, and a float converted to an
 * integer type, follow Java's rules on every target, where C leaves them
 * undefined (x86 traps on the first two, ARM64 gives 0):
 *  - `x / 0` and `x % 0` panic with the category `division_by_zero`;
 *  - the most negative value divided by -1 is itself, and its remainder 0;
 *  - a shift count is masked to the width C shifts in (`& 31`, `& 63`),
 *    and a left shift of a signed value runs in unsigned, so a bit shifted
 *    into the sign is defined;
 *  - a float converted to an integer saturates at the type's range, NaN 0.
 * A constant operand that keeps C defined keeps C's own operator: a divisor
 * other than 0 and -1, a count inside the width, a float inside the range.
 * The helpers are in the prelude (emit_int_edge_helpers, codegen.c). */

/* The width an integer operation runs in, as C's conversions give it. */
typedef enum { AE_IW_NONE = 0, AE_IW_I32, AE_IW_U32, AE_IW_I64, AE_IW_U64 } AeIntWidth;

static int ie_int_kind(const Type* t) {
    if (!t) return 0;
    switch (t->kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32:
        case TYPE_UINT16: case TYPE_UINT8: case TYPE_BYTE: case TYPE_DURATION:
            return 1;
        default:
            return 0;
    }
}

static int ie_is_64(TypeKind k) {
    return k == TYPE_INT64 || k == TYPE_UINT64 || k == TYPE_DURATION;
}

/* The kind an operand computes in: its own, or a 64-bit result's when the
 * operand is narrower (#697 widens it before the operation). */
static TypeKind ie_effective(const Type* t, const Type* result) {
    if (result && (result->kind == TYPE_INT64 || result->kind == TYPE_UINT64) &&
        !ie_is_64(t->kind))
        return result->kind;
    return t->kind;
}

/* `/` and `%`: C's usual arithmetic conversions of both operands. */
static AeIntWidth ie_arith_width(const Type* l, const Type* r, const Type* result) {
    if (!ie_int_kind(l) || !ie_int_kind(r)) return AE_IW_NONE;
    TypeKind a = ie_effective(l, result), b = ie_effective(r, result);
    if (ie_is_64(a) || ie_is_64(b))
        return (a == TYPE_UINT64 || b == TYPE_UINT64) ? AE_IW_U64 : AE_IW_I64;
    return (a == TYPE_UINT32 || b == TYPE_UINT32) ? AE_IW_U32 : AE_IW_I32;
}

/* `<<` and `>>`: the promoted left operand. */
static AeIntWidth ie_shift_width(const Type* l, const Type* r, const Type* result) {
    if (!ie_int_kind(l) || !ie_int_kind(r)) return AE_IW_NONE;
    TypeKind a = ie_effective(l, result);
    if (a == TYPE_UINT64) return AE_IW_U64;
    if (ie_is_64(a)) return AE_IW_I64;
    return a == TYPE_UINT32 ? AE_IW_U32 : AE_IW_I32;
}

static const char* ie_c_type(AeIntWidth w) {
    switch (w) {
        case AE_IW_U32: return "uint32_t";
        case AE_IW_I64: return "int64_t";
        case AE_IW_U64: return "uint64_t";
        default: return "int";
    }
}

static const char* ie_suffix(AeIntWidth w) {
    switch (w) {
        case AE_IW_U32: return "u32";
        case AE_IW_I64: return "i64";
        case AE_IW_U64: return "u64";
        default: return "i32";
    }
}

static int ie_signed(AeIntWidth w) { return w == AE_IW_I32 || w == AE_IW_I64; }
static int ie_bits(AeIntWidth w) { return (w == AE_IW_I64 || w == AE_IW_U64) ? 64 : 32; }

/* An integer constant the compiler reads: a literal, negated or not, and in
 * a file-scope constant's initializer, whose C must stay a constant
 * expression, a constant it names. */
static int ie_const_value(CodeGenerator* gen, const ASTNode* e, long long* out, int depth) {
    if (!e || depth > 32) return 0;
    if (e->type == AST_UNARY_EXPRESSION && e->value && e->child_count == 1 &&
        (strcmp(e->value, "-") == 0 || strcmp(e->value, "+") == 0)) {
        long long v;
        if (!ie_const_value(gen, e->children[0], &v, depth + 1)) return 0;
        *out = e->value[0] == '-' ? (long long)(0ULL - (unsigned long long)v) : v;
        return 1;
    }
    if (e->type == AST_LITERAL && e->value && ie_int_kind(e->node_type)) {
        /* The lexer removes digit separators. Never parse a bounded prefix:
         * padding with zeros can push significant digits past any cutoff. */
        const char* s = e->value;
        int neg = 0;
        if (*s == '-' || *s == '+') neg = *s++ == '-';
        int base = 10;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) { base = 8; s += 2; }
        else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; s += 2; }
        if (!*s) return 0;
        char* end = NULL;
        errno = 0;
        unsigned long long m = strtoull(s, &end, base);
        while (end && (*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L')) end++;
        if (errno || !end || *end) return 0;
        *out = (long long)(neg ? 0ULL - m : m);
        return 1;
    }
    if (gen->in_const_init && e->type == AST_IDENTIFIER && e->value) {
        ASTNode* cd = file_scope_value_const(gen->program, e->value);
        if (cd && cd->child_count > 0) return ie_const_value(gen, cd->children[0], out, depth + 1);
    }
    return 0;
}

/* `v` read in width `w`, as C converts it there. */
static long long ie_in_width(long long v, AeIntWidth w) {
    switch (w) {
        case AE_IW_I32: return (long long)(int)(unsigned int)(unsigned long long)v;
        case AE_IW_U32: return (long long)(unsigned int)(unsigned long long)v;
        default: return v;
    }
}

/* Only consider a scalar that feeds its own next iteration through
 * signed arithmetic. Independent remainders can vectorize as written. */
static int serial_input(ASTNode* e, const char* name, int depth) {
    if (!e || depth > 32 || !e->node_type || e->node_type->kind != TYPE_INT) return -1;
    if (e->type == AST_LITERAL) return 0;
    if (e->type == AST_IDENTIFIER && e->value) return !strcmp(e->value, name);
    if (e->type != AST_BINARY_EXPRESSION || e->child_count != 2 || !e->value ||
        (strcmp(e->value, "+") && strcmp(e->value, "-") && strcmp(e->value, "*"))) return -1;
    int a = serial_input(e->children[0], name, depth + 1);
    int b = serial_input(e->children[1], name, depth + 1);
    return a < 0 || b < 0 ? -1 : a || b;
}

/* A shift and a difference can execute in parallel, unlike the usual
 * shift, subtract, add sequence for x * (2^k - 1) + y. Widen only the
 * subtraction so it cannot overflow, and do the shift and sum in u32.
 * Restrict operands to int names. No calls, duplicated reads or conversions. */
static int emit_shift_add(CodeGenerator* gen, ASTNode* e) {
    if (!gen->loop_nest_depth || gen->in_const_init || e->child_count != 2 ||
        !e->node_type || e->node_type->kind != TYPE_INT) return 0;
    ASTNode* mul = e->children[0];
    ASTNode* y = e->children[1];
    if (!mul || mul->type != AST_BINARY_EXPRESSION || mul->child_count != 2 ||
        !mul->value || strcmp(mul->value, "*") || !mul->node_type ||
        mul->node_type->kind != TYPE_INT || !y || y->type != AST_IDENTIFIER ||
        !y->node_type || y->node_type->kind != TYPE_INT) return 0;
    ASTNode* x = mul->children[0];
    ASTNode* m = mul->children[1];
    long long factor;
    if (!x || x->type != AST_IDENTIFIER || !x->node_type || x->node_type->kind != TYPE_INT ||
        !m || m->type != AST_LITERAL || !m->node_type || m->node_type->kind != TYPE_INT ||
        !m->value || (m->value[0] == '0' && isdigit((unsigned char)m->value[1])) ||
        !ie_const_value(gen, m, &factor, 0) || factor < 15 || factor > INT32_MAX ||
        (factor & (factor + 1))) return 0;
    unsigned k = 0;
    for (; factor; factor >>= 1) ++k;
    fprintf(gen->output, "_ae_shift_add_i32(");
    generate_read(gen, x);
    fprintf(gen->output, ", ");
    generate_read(gen, y);
    fprintf(gen->output, ", %u)", k);
    return 1;
}

int serial_reciprocal(long long d, long long* multiplier, unsigned* shift) {
    if (d < 3 || d > INT32_MAX || !(d & (d - 1))) return 0;
    /* Find the smallest shift for which rounding up changes x/d by
     * less than 1/d, except at INT_MIN where the error can be -1/d.
     * A negative input can land exactly on the next lower integer: floor
     * still gives trunc(x/d) - 1. For a negative exact multiple, the
     * nonzero error is essential. Correct the dividend in parallel with
     * the product. The multiplier fits in 32 unsigned bits, so the signed
     * 64-bit product also fits when x is INT_MIN. */
    for (unsigned k = 31; k <= 62; k++) {
        int64_t scale = INT64_C(1) << k;
        int64_t m = scale / d + 1;
        if (m > UINT32_MAX) return 0;
        if (m * d - scale > (scale >> 31)) continue;
        if (m <= INT32_MAX) return 0;  /* Native signed multiply suffices. */
        *multiplier = m;
        *shift = k;
        return 1;
    }
    return 0;
}

static int emit_serial_remainder(CodeGenerator* gen, ASTNode* e) {
    ASTNode* block = gen->range_block;
    if (!gen->loop_nest_depth || !block || block->child_count != 1 ||
        !e->node_type || e->node_type->kind != TYPE_INT) return 0;
    ASTNode* s = block->children[0];
    if (!s) return 0;
    if (s->type == AST_EXPRESSION_STATEMENT && s->child_count == 1) s = s->children[0];
    if (!s) return 0;
    const char* name = NULL;
    if (s->type == AST_VARIABLE_DECLARATION && s->child_count == 1 && s->children[0] == e)
        name = s->value;
    else if ((s->type == AST_ASSIGNMENT || (s->type == AST_BINARY_EXPRESSION &&
              s->value && !strcmp(s->value, "="))) && s->child_count == 2 &&
              s->children[1] == e && s->children[0]->type == AST_IDENTIFIER)
        name = s->children[0]->value;
    ASTNode* x = e->children[0];
    ASTNode* divisor = e->children[1];
    long long d;
    if (!name || divisor->type != AST_LITERAL || !divisor->node_type ||
        divisor->node_type->kind != TYPE_INT || !divisor->value) return 0;
    /* The ordinary C path preserves a bare leading zero, which C reads
     * as octal. Do not reinterpret that spelling as a decimal divisor. */
    if (divisor->value[0] == '0' && isdigit((unsigned char)divisor->value[1])) return 0;
    if (!ie_const_value(gen, divisor, &d, 0) ||
        serial_input(x, name, 0) != 1) return 0;

    long long m;
    unsigned k;
    if (!serial_reciprocal(d, &m, &k)) return 0;
    fprintf(gen->output, "_ae_serial_mod_i32(");
    generate_read(gen, x);
    fprintf(gen->output, ", %lld, %lldLL, %u)", d, m, k);
    return 1;
}

static void ie_emit_operand(CodeGenerator* gen, ASTNode* n, const char* text) {
    if (text) fputs(text, gen->output);
    else generate_read(gen, n);
}

/* A comparison of a signed integer with an unsigned one compares their
 * values. C converts the signed operand to the unsigned type first (its
 * usual arithmetic conversions), so `-1 < u` was false for every `uint32`
 * or `uint64` u, and a `uint64` 3 was not greater than a `long` -5: the
 * hazard in any reader that holds a count read from its input in a
 * `uint64` and compares it with a signed remainder. Only the pairs C gets
 * wrong take this path: an `int` beside a `uint32`, and an `int` or `long`
 * beside a `uint64`. A `long` beside a `uint32` is right already (the
 * `uint32` widens to `long`), and the narrower unsigned types promote to
 * `int`. A comparison with a constant on either side keeps C's operator
 * (the constant takes the other side's type). Otherwise the operands go
 * through _ae_cmp_su (the prelude), each evaluated once. */
static int ie_signed_kind(const Type* t) {
    return t && (t->kind == TYPE_INT || t->kind == TYPE_INT64);
}

static int mixed_sign_compare(const ASTNode* e, int* signed_left) {
    if (!e || e->type != AST_BINARY_EXPRESSION || e->child_count != 2 || !e->value) return 0;
    const char* op = e->value;
    if (strcmp(op, "<") && strcmp(op, "<=") && strcmp(op, ">") && strcmp(op, ">=") &&
        strcmp(op, "==") && strcmp(op, "!="))
        return 0;
    const Type* lt = e->children[0]->node_type;
    const Type* rt = e->children[1]->node_type;
    if (!lt || !rt) return 0;
    const Type* st;
    const Type* ut;
    if (ie_signed_kind(lt) && (rt->kind == TYPE_UINT32 || rt->kind == TYPE_UINT64)) {
        st = lt; ut = rt; *signed_left = 1;
    } else if (ie_signed_kind(rt) && (lt->kind == TYPE_UINT32 || lt->kind == TYPE_UINT64)) {
        st = rt; ut = lt; *signed_left = 0;
    } else {
        return 0;
    }
    /* `long` beside `uint32`: C widens the uint32 to long and is right. */
    if (st->kind == TYPE_INT64 && ut->kind == TYPE_UINT32) return 0;
    return 1;
}

static int emit_mixed_sign_compare(CodeGenerator* gen, ASTNode* e) {
    int signed_left = 0;
    if (!mixed_sign_compare(e, &signed_left)) return 0;
    /* A constant on either side takes the other side's type, as in C:
     * `get_le64(b, 0) != 0xFFFFFFFFFFFFFFFF` compares the bits it names,
     * and that is how a bit pattern too wide for a signed literal is
     * written. Only two values neither of which is a constant compare by
     * value. */
    int64_t ignored = 0;
    if (gen->in_const_init || contract_eval_int64(e->children[0], gen->program, &ignored) ||
        contract_eval_int64(e->children[1], gen->program, &ignored))
        return 0;
    ASTNode* s = e->children[signed_left ? 0 : 1];
    ASTNode* u = e->children[signed_left ? 1 : 0];
    const char* op = e->value;
    /* `s op u` is `cmp op 0`; `u op s` is `0 op cmp`. */
    fprintf(gen->output, "(");
    if (!signed_left) fprintf(gen->output, "0 %s ", op);
    fprintf(gen->output, "_ae_cmp_su((int64_t)(");
    generate_read(gen, s);
    fprintf(gen->output, "), (uint64_t)(");
    generate_read(gen, u);
    fprintf(gen->output, "))");
    if (signed_left) fprintf(gen->output, " %s 0", op);
    fprintf(gen->output, ")");
    return 1;
}

/* #3524: emits `l op r` for an integer `/`, `%`, `<<` or `>>` where C's own
 * operator is not defined for every value, and returns 1. Returns 0 having
 * emitted nothing where it is (a constant operand that keeps it so), or when
 * the operands are no integers; the caller emits C's operator then. `l_text`
 * is the left operand's C when it has no node (a compound assignment's
 * target, read twice there as C's `x op= y` reads it). `result` is the
 * operation's type, whose 64 bits widen a narrower operand (#697); NULL for
 * a compound assignment, which C computes in its operands' own types. */
/* What emit_int_edge_op makes of `l op r`: 0 when C's operator is left as
 * it is, else 1, with the width, the constant divisor or count if there is
 * one, and whether it is one. */
static int int_edge_plan(CodeGenerator* gen, const char* op, Type* lt, ASTNode* r,
                         Type* result, AeIntWidth* w_out, long long* c_out, int* const_out) {
    if (!op || !r) return 0;
    int is_div = strcmp(op, "/") == 0, is_mod = strcmp(op, "%") == 0;
    int is_shl = strcmp(op, "<<") == 0, is_shr = strcmp(op, ">>") == 0;
    if (!is_div && !is_mod && !is_shl && !is_shr) return 0;
    if (result && !ie_int_kind(result)) return 0;
    Type* rt = r->node_type;
    AeIntWidth w = (is_div || is_mod) ? ie_arith_width(lt, rt, result)
                                      : ie_shift_width(lt, rt, result);
    if (w == AE_IW_NONE) return 0;
    long long c = 0;
    int is_const = ie_const_value(gen, r, &c, 0);
    if (is_div || is_mod) {
        long long cv = ie_in_width(c, w);
        int minus_one = ie_signed(w) && cv == -1;
        if (is_const && cv != 0 && !minus_one) return 0;
        /* A static's initializer calls nothing. -1 is the wrap, or 0; a
         * zero never gets here, the checker refuses it (#3524), and a
         * divisor no constant gives is left to C's compiler. */
        if (gen->in_const_init && (!is_const || !minus_one)) return 0;
    } else if (is_shr && is_const && c >= 0 && c < ie_bits(w)) {
        /* A right shift by a count inside the width is C's own. */
        return 0;
    }
    *w_out = w;
    *c_out = c;
    *const_out = is_const;
    return 1;
}

int int_edge_op_applies(CodeGenerator* gen, const char* op, Type* lt, ASTNode* r,
                        Type* result) {
    AeIntWidth w;
    long long c;
    int k;
    return int_edge_plan(gen, op, lt, r, result, &w, &c, &k);
}

int emit_int_edge_op(CodeGenerator* gen, const char* op, ASTNode* l, const char* l_text,
                     Type* lt, ASTNode* r, Type* result, const ASTNode* pos) {
    AeIntWidth w = AE_IW_NONE;
    long long c = 0;
    int is_const = 0;
    if (!int_edge_plan(gen, op, lt, r, result, &w, &c, &is_const)) return 0;
    int is_div = strcmp(op, "/") == 0, is_mod = strcmp(op, "%") == 0;
    int is_shl = strcmp(op, "<<") == 0;
    const char* ct = ie_c_type(w);
    FILE* o = gen->output;
    if (is_div || is_mod) {
        if (gen->in_const_init) {
            if (is_mod) {
                fprintf(o, "((%s)0)", ct);
            } else {
                fprintf(o, "((%s)(0%s - (%s)(", ct, ie_bits(w) == 64 ? "ULL" : "u",
                        ie_bits(w) == 64 ? "uint64_t" : "unsigned int");
                ie_emit_operand(gen, l, l_text);
                fprintf(o, ")))");
            }
            return 1;
        }
        fprintf(o, "_ae_%s_%s(", is_div ? "div" : "mod", ie_suffix(w));
        ie_emit_operand(gen, l, l_text);
        fprintf(o, ", ");
        generate_read(gen, r);
        fprintf(o, ", \"division_by_zero: division by zero at \" ");
        emit_slice_diag_file(gen, pos);
        fprintf(o, " \":%d:%d\")", pos ? pos->line : 0, pos ? pos->column : 0);
        return 1;
    }
    /* `((T)(((U)(l)) << n))` for a signed left shift, `(((T)(l)) op n)`
     * otherwise; `n` is the count masked, or a constant one as it is. */
    int bits = ie_bits(w);
    int in_range = is_const && c >= 0 && c < bits;
    int via_unsigned = is_shl && ie_signed(w);
    if (via_unsigned)
        fprintf(o, "((%s)(((%s)(", ct, bits == 64 ? "uint64_t" : "unsigned int");
    else
        fprintf(o, "(((%s)(", ct);
    ie_emit_operand(gen, l, l_text);
    fprintf(o, ")) %s ", is_shl ? "<<" : ">>");
    if (in_range) {
        generate_read(gen, r);
    } else if (is_const) {
        fprintf(o, "%lld", (long long)((unsigned long long)c & (unsigned long long)(bits - 1)));
    } else {
        fprintf(o, "((");
        generate_read(gen, r);
        fprintf(o, ") & %d)", bits - 1);
    }
    fprintf(o, via_unsigned ? "))" : ")");
    return 1;
}

/* #3524: `/` and `%` on integer lanes (i32x4, i64x2, i16x8, i32x8) follow
 * the scalar rules lane by lane: a zero divisor in any lane panics with the
 * category `division_by_zero` and the operation's position, and a lane's
 * most negative value divided by -1 is itself, its remainder 0. They go
 * through the _ae_<lanes>_div_checked / _mod_checked helpers (codegen.c),
 * except for a constant scalar divisor other than 0 and -1, which keeps
 * C's operator (or the eight-lane _ae_i32x8_div / _mod): no lane can be 0
 * or -1 there. */
static const struct { TypeKind k; const char* p; const char* v; const char* e; int bits; }
    lane_int_kinds[] = {
        { TYPE_I32X4, "i32x4", "AeI32x4", "int32_t", 32 },
        { TYPE_I64X2, "i64x2", "AeI64x2", "int64_t", 64 },
        { TYPE_I16X8, "i16x8", "AeI16x8", "int16_t", 16 },
        { TYPE_I32X8, "i32x8", "AeI32x8", "int32_t", 32 },
        { TYPE_I64X4, "i64x4", "AeI64x4", "int64_t", 64 },
    };

static int lane_int_index(TypeKind k) {
    for (int i = 0; i < (int)(sizeof(lane_int_kinds) / sizeof(lane_int_kinds[0])); i++)
        if (lane_int_kinds[i].k == k) return i;
    return -1;
}

/* The integer lane kind `l op r` divides in, for `/` and `%`: the kind of
 * the operand that is an integer lane value. TYPE_UNKNOWN for anything else
 * (a float lane, two scalars). */
TypeKind lane_int_div_kind(const char* op, const Type* lt, const Type* rt) {
    if (!op || (strcmp(op, "/") != 0 && strcmp(op, "%") != 0)) return TYPE_UNKNOWN;
    if (lt && lane_int_index(lt->kind) >= 0) return lt->kind;
    if (rt && lane_int_index(rt->kind) >= 0) return rt->kind;
    return TYPE_UNKNOWN;
}

/* Does `op` (`/` or `%`) on lanes of kind `vk` by `r` need the checked
 * helper? Not for a constant scalar divisor other than 0 and -1, read in
 * the lane's width (a splat converts it there). */
int lane_int_div_applies(CodeGenerator* gen, const char* op, TypeKind vk, ASTNode* r) {
    int ki = lane_int_index(vk);
    if (!op || (strcmp(op, "/") != 0 && strcmp(op, "%") != 0) || ki < 0 || !r) return 0;
    if (r->node_type && r->node_type->kind == vk) return 1;
    long long c = 0;
    if (!ie_const_value(gen, r, &c, 0)) return 1;
    int bits = lane_int_kinds[ki].bits;
    long long cv = bits == 16 ? (long long)(int16_t)(uint16_t)(unsigned long long)c
                 : bits == 32 ? (long long)(int32_t)(uint32_t)(unsigned long long)c
                 : c;
    return cv == 0 || cv == -1;
}

/* An operand of a lane division: a lane value as it is, a scalar splat. */
static void lane_div_operand(CodeGenerator* gen, ASTNode* n, const char* text, int ki) {
    if (text) {
        fputs(text, gen->output);
    } else if (n->node_type && n->node_type->kind == lane_int_kinds[ki].k) {
        generate_expression(gen, n);
    } else if (lane_wide_prefix(lane_int_kinds[ki].k)) {
        /* A 256-bit lane value may be two halves (a struct): its splat. */
        TypeKind wk = lane_int_kinds[ki].k;
        fprintf(gen->output, "_ae_%s_splat((%s)(", lane_wide_prefix(wk), lane_wide_scalar(wk));
        generate_expression(gen, n);
        fprintf(gen->output, "))");
    } else {
        fprintf(gen->output, "((%s){0} + (%s)(", lane_int_kinds[ki].v, lane_int_kinds[ki].e);
        generate_expression(gen, n);
        fprintf(gen->output, "))");
    }
}

/* Emits `l op r` on lanes of kind `vk` through the checked helper and
 * returns 1, or returns 0 having emitted nothing when C's operator stays
 * (lane_int_div_applies). `l_text` is the left operand's C when it has no
 * node (a compound assignment's target); `pos` is the operation. */
int emit_lane_int_div(CodeGenerator* gen, const char* op, ASTNode* l, const char* l_text,
                      TypeKind vk, ASTNode* r, const ASTNode* pos) {
    if (!lane_int_div_applies(gen, op, vk, r)) return 0;
    int ki = lane_int_index(vk);
    FILE* o = gen->output;
    fprintf(o, "_ae_%s_%s_checked(", lane_int_kinds[ki].p, op[0] == '/' ? "div" : "mod");
    lane_div_operand(gen, l, l_text, ki);
    fprintf(o, ", ");
    lane_div_operand(gen, r, NULL, ki);
    fprintf(o, ", \"division_by_zero: division by zero at \" ");
    emit_slice_diag_file(gen, pos);
    fprintf(o, " \":%d:%d\")", pos ? pos->line : 0, pos ? pos->column : 0);
    return 1;
}

/* #3524: the suffix of the helper a float converted to integer type `t`
 * saturates through, or NULL when `t` is no integer type. An `int8_t` or
 * `int16_t` (an int's kind) saturates at its own width. */
static const char* f2i_suffix(const Type* t) {
    if (!t) return NULL;
    if (t->c_alias && t->kind == TYPE_INT) {
        if (strcmp(t->c_alias, "int8_t") == 0) return "i8";
        if (strcmp(t->c_alias, "int16_t") == 0) return "i16";
    }
    switch (t->kind) {
        case TYPE_INT: return "i32";
        case TYPE_INT64: case TYPE_DURATION: return "i64";
        case TYPE_UINT64: return "u64";
        case TYPE_UINT32: return "u32";
        case TYPE_UINT16: return "u16";
        case TYPE_UINT8: case TYPE_BYTE: return "u8";
        default: return NULL;
    }
}

static int ie_float_kind(const Type* t) {
    return t && (t->kind == TYPE_FLOAT || t->kind == TYPE_FLOAT32 || t->kind == TYPE_LONGDOUBLE);
}

/* A float constant the compiler reads: a literal, negated or not, and in a
 * constant's initializer a constant it names. */
static int f2i_const_value(CodeGenerator* gen, const ASTNode* e, double* out, int depth) {
    if (!e || depth > 32) return 0;
    if (e->type == AST_UNARY_EXPRESSION && e->value && e->child_count == 1 &&
        (strcmp(e->value, "-") == 0 || strcmp(e->value, "+") == 0)) {
        if (!f2i_const_value(gen, e->children[0], out, depth + 1)) return 0;
        if (e->value[0] == '-') *out = -*out;
        return 1;
    }
    if (e->type == AST_LITERAL && e->value && ie_float_kind(e->node_type)) {
        char* end = NULL;
        double v = strtod(e->value, &end);
        if (!end || end == e->value) return 0;
        *out = v;
        return 1;
    }
    if (gen->in_const_init && e->type == AST_IDENTIFIER && e->value) {
        ASTNode* cd = file_scope_value_const(gen->program, e->value);
        if (cd && cd->child_count > 0) return f2i_const_value(gen, cd->children[0], out, depth + 1);
    }
    return 0;
}

/* #3524: emits the float value `v` converted to the integer type `t`,
 * saturating, and returns 1; returns 0 having emitted nothing when `v` is
 * no float or `t` no integer type. A constant inside the range is C's cast,
 * one outside it the limit it saturates at, so a static's initializer stays
 * a constant expression. */
int emit_float_to_int(CodeGenerator* gen, ASTNode* v, Type* t) {
    if (!v || !ie_float_kind(v->node_type)) return 0;
    const char* sfx = f2i_suffix(t);
    if (!sfx) return 0;
    static const struct { const char* sfx; double lo, hi; const char* min; const char* max; } r[] = {
        { "i8",  -129.0, 128.0, "(-128)", "127" },
        { "i16", -32769.0, 32768.0, "(-32768)", "32767" },
        { "i32", -2147483649.0, 2147483648.0, "(-2147483647 - 1)", "2147483647" },
        { "i64", -9223372036854775808.0, 9223372036854775808.0, "INT64_MIN", "INT64_MAX" },
        { "u8",  -1.0, 256.0, "0", "255" },
        { "u16", -1.0, 65536.0, "0", "65535" },
        { "u32", -1.0, 4294967296.0, "0", "4294967295u" },
        { "u64", -1.0, 18446744073709551616.0, "0", "UINT64_MAX" },
    };
    const char* ct = get_c_type(t);
    double c = 0;
    if (f2i_const_value(gen, v, &c, 0)) {
        for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
            if (strcmp(r[i].sfx, sfx) != 0) continue;
            if (c != c) { fprintf(gen->output, "((%s)0)", ct); return 1; }
            if (c > r[i].lo && c < r[i].hi) break;
            fprintf(gen->output, "((%s)%s)", ct, c <= r[i].lo ? r[i].min : r[i].max);
            return 1;
        }
        fprintf(gen->output, "((%s)(", ct);
        generate_read(gen, v);
        fprintf(gen->output, "))");
        return 1;
    }
    if (gen->in_const_init) {
        /* No call in a static's initializer: C's compiler folds the cast. */
        fprintf(gen->output, "((%s)(", ct);
        generate_read(gen, v);
        fprintf(gen->output, "))");
        return 1;
    }
    fprintf(gen->output, "((%s)_ae_%s2%s(", ct,
            v->node_type->kind == TYPE_LONGDOUBLE ? "ld" : "f", sfx);
    generate_read(gen, v);
    fprintf(gen->output, "))");
    return 1;
}

/* #3524: `x op= r` with an integer target `x` (C `l_text`, of type `t`)
 * and a float `r`: emits `x = x op r` with the float result converted into
 * `x` saturating. Returns 0 having emitted nothing for other operands. */
int emit_float_op_to_int(CodeGenerator* gen, const char* l_text, char op, ASTNode* r, Type* t) {
    if (!r || !op || !ie_float_kind(r->node_type) || !strchr("+-*/%", op)) return 0;
    const char* sfx = f2i_suffix(t);
    if (!sfx) return 0;
    fprintf(gen->output, "%s = ((%s)_ae_%s2%s(", l_text, get_c_type(t),
            r->node_type->kind == TYPE_LONGDOUBLE ? "ld" : "f", sfx);
    if (op == '%') {
        /* The float remainder (emit_float_rem), of the target read as a
         * float. */
        fprintf(gen->output, "%s((%s)%s, ", float_rem_macro(r->node_type),
                get_c_type(r->node_type), l_text);
        generate_read(gen, r);
        fprintf(gen->output, ")))");
        return 1;
    }
    fprintf(gen->output, "%s %c (", l_text, op);
    generate_read(gen, r);
    fprintf(gen->output, ")))");
    return 1;
}

/* The macro computing a float `%` in type `t` (codegen.c's prelude), NULL
 * for any other type. */
const char* float_rem_macro(const Type* t) {
    if (!t) return NULL;
    switch (t->kind) {
        case TYPE_FLOAT: return "_AE_FMOD";
        case TYPE_FLOAT32: return "_AE_FMODF";
        case TYPE_LONGDOUBLE: return "_AE_FMODL";
        default: return NULL;
    }
}

/* `l % r` of floating type `t`: the remainder of the quotient truncated
 * toward zero, with the sign of `l`, as Java's `%` on floats, which is C's
 * fmod: `-7.5 % 2.0` is -1.5, a zero divisor gives NaN and no panic (a
 * float division by zero is no error either). C has no `%` on floating
 * types: the C of one did not compile. `l_text` is the left operand's C
 * when it has no node (a compound assignment's target). Returns 0, having
 * emitted nothing, for any other type. */
int emit_float_rem(CodeGenerator* gen, ASTNode* l, const char* l_text, ASTNode* r, const Type* t) {
    const char* m = float_rem_macro(t);
    if (!m || !r || (!l && !l_text)) return 0;
    fprintf(gen->output, "%s(", m);
    if (l_text) fputs(l_text, gen->output);
    else generate_expression(gen, l);
    fprintf(gen->output, ", ");
    generate_expression(gen, r);
    fprintf(gen->output, ")");
    return 1;
}

/* #3527: how a value of type `t` is written by an interpolation, print or
 * println. Each kind names its conversion, and the int ones are int on
 * purpose: `int` itself, the types narrower than it (`byte`, `uint8`,
 * `uint16`, which C promotes to an int) and an enum (an int in C). Anything
 * else has no conversion, PF_NONE, and the caller refuses it with
 * print_fmt_refuse: it fell through to `%d` before, and a value that is
 * really a pointer, a double or a 64-bit count read through `%d` is
 * undefined. `Isolated[T]` is its `T`. A type left unresolved by the checker
 * (an untyped struct field, the result of a function that returns a call
 * through an erased `fn`) is the C `int` get_c_type stores every such value
 * as, the legacy default it warns of where the value is declared, so it is
 * written as that int: the conversion follows the storage. A value with no
 * type at all is refused. */
PrintFmt print_fmt_of(const Type* t) {
    while (t && t->kind == TYPE_ISOLATED) t = t->element_type;
    if (!t) return PF_NONE;
    switch (t->kind) {
        case TYPE_INT: case TYPE_BYTE: case TYPE_UINT8: case TYPE_UINT16: case TYPE_ENUM:
        case TYPE_UNKNOWN:
            return PF_INT;
        case TYPE_UINT32: return PF_UINT;
        case TYPE_INT64: return PF_LONG;
        case TYPE_UINT64: return PF_ULONG;
        case TYPE_DURATION: return PF_DURATION;
        case TYPE_FLOAT: case TYPE_FLOAT32: return PF_DOUBLE;
        case TYPE_LONGDOUBLE: return PF_LDOUBLE;
        case TYPE_BOOL: return PF_BOOL;
        case TYPE_STRING: case TYPE_PTR: return PF_STRING;
        default: return PF_NONE;
    }
}

/* #3527: report that `v`, a value `what` writes (an interpolation, print,
 * println), has a type no conversion writes: a compile error naming the
 * type. The caller emits a placeholder; the build stops at the error. */
void print_fmt_refuse(CodeGenerator* gen, const ASTNode* v, const char* what) {
    (void)gen;
    const char* msg = "";
    const Type* t = v ? v->node_type : NULL;
    while (t && t->kind == TYPE_ISOLATED) t = t->element_type;
    if (!t)
        msg = aether_internf("%s cannot write this value: it has no type", what);
    else
        msg = aether_internf("%s cannot write a value of type %s", what,
                 type_spelled((Type*)t));
    aether_error_full(msg, v ? v->line : 0, v ? v->column : 0,
                      "it writes numbers, bool, string, ptr, enums and durations; convert the "
                      "value to one of those first (a field of it, or `string.from_int(n)`)",
                      what, AETHER_ERR_TYPE_MISMATCH);
}

/* #3527: `print(v)` / `println(v)` (`newline`) of one value that is no
 * string or ptr, written with its kind's conversion; a kind with none is
 * the compile error print_fmt_refuse reports, and `(void)0` stands in. */
void emit_print_scalar(CodeGenerator* gen, ASTNode* v, int newline) {
    PrintFmt pf = print_fmt_of(v->node_type);
    const char* nl = newline ? "\\n" : "";
    const char* call = "printf";
    const char* conv = "%d";
    switch (pf) {
        case PF_INT: break;
        case PF_UINT: conv = "%u"; break;
        case PF_LONG: conv = "%lld"; break;
        case PF_ULONG: conv = "%llu"; break;
        /* The runtime formatter: a duration's text (#3526), and '.' for a
         * float's radix whatever the process locale (#3525). */
        case PF_DURATION: call = "_aether_interp_print"; conv = "%D"; break;
        case PF_DOUBLE: call = "_aether_interp_print"; conv = "%f"; break;
        case PF_LDOUBLE: call = "_aether_interp_print"; conv = "%Lf"; break;
        case PF_BOOL:
            fprintf(gen->output, "printf(\"%%s%s\", (", nl);
            generate_expression(gen, v);
            fprintf(gen->output, ") ? \"true\" : \"false\")");
            return;
        case PF_STRING: case PF_NONE:
            print_fmt_refuse(gen, v, newline ? "println" : "print");
            fprintf(gen->output, "(void)0");
            return;
    }
    fprintf(gen->output, "%s(\"%s%s\", %s(", call, conv, nl, print_fmt_arg_cast(pf));
    generate_expression(gen, v);
    fprintf(gen->output, "))");
}

/* #3527: in `print("...%s...", v)` (a literal format), the conversion the
 * format gets for `v`, whatever the program wrote, and `v` as it reads it.
 * A kind with no conversion is refused, and `0` stands in for it. */
void emit_print_format_spec(CodeGenerator* gen, ASTNode* v) {
    switch (print_fmt_of(v->node_type)) {
        case PF_INT: fprintf(gen->output, "%%d"); break;
        case PF_UINT: fprintf(gen->output, "%%u"); break;
        case PF_LONG: fprintf(gen->output, "%%lld"); break;
        case PF_ULONG: fprintf(gen->output, "%%llu"); break;
        case PF_DURATION: fprintf(gen->output, "%%D"); break;
        case PF_DOUBLE: fprintf(gen->output, "%%f"); break;
        case PF_LDOUBLE: fprintf(gen->output, "%%Lf"); break;
        case PF_BOOL: case PF_STRING: fprintf(gen->output, "%%s"); break;
        case PF_NONE:
            print_fmt_refuse(gen, v, "a print format");
            fprintf(gen->output, "%%d");
            break;
    }
}

void emit_print_format_arg(CodeGenerator* gen, ASTNode* v) {
    PrintFmt pf = print_fmt_of(v->node_type);
    if (pf == PF_BOOL) {
        fprintf(gen->output, "(");
        generate_expression(gen, v);
        fprintf(gen->output, ") ? \"true\" : \"false\"");
    } else if (pf == PF_STRING) {
        fprintf(gen->output, "_aether_safe_str(");
        generate_expression(gen, v);
        fprintf(gen->output, ")");
    } else if (pf == PF_NONE) {
        fprintf(gen->output, "0");
    } else {
        fprintf(gen->output, "%s(", print_fmt_arg_cast(pf));
        generate_expression(gen, v);
        fprintf(gen->output, ")");
    }
}

/* The `(T)` a value written with conversion `f` is passed as: the type the
 * conversion reads, so a value stored wider (a single-scalar message field
 * rides an intptr_t payload slot) or narrower is read as it. */
const char* print_fmt_arg_cast(PrintFmt f) {
    switch (f) {
        case PF_INT: return "(int)";
        case PF_UINT: return "(unsigned int)";
        case PF_LONG: case PF_DURATION: return "(long long)";
        case PF_ULONG: return "(unsigned long long)";
        case PF_DOUBLE: return "(double)";
        case PF_LDOUBLE: return "(long double)";
        default: return "";
    }
}

/* #3568: the call a statement temporary is being made for, emitted as the
 * call itself inside it. */
static ASTNode* g_slice_stmt_inner = NULL;

/* `dst = <the value slot `slot` of a (value, err) tuple>`, of type `t`: moved
 * out, or (`retain`) a reference of its own taken where a place holds the
 * tuple. An array goes into its result struct, which `dst` is. One
 * expression. */
static void emit_result_slot_out(CodeGenerator* gen, Type* t, const char* dst, const char* slot,
                                 int retain) {
    int arr = type_is_sized_array(t);
    if (arr)
        fprintf(gen->output, "(void)memcpy((void*)&%s, (const void*)%s, sizeof(%s))", dst, slot, dst);
    else
        fprintf(gen->output, "%s = %s", dst, slot);
    if (retain)
        fprintf(gen->output, ", %s", own_retain_expr(gen, t, arr ? cg_internf("%s.a", dst) : dst));
}

/* A call's fresh slice read in place (slice_own.c's `slice_stmt_temp`): the
 * reference it hands over is held in a temporary declared ahead of the
 * statement, which gives back the one before when the statement runs again
 * and is released at its block's every exit, as a temporary string a view
 * may point into is (push_scoped_temp_free). */
static void emit_slice_stmt_temp(CodeGenerator* gen, ASTNode* call) {
    static int seq = 0;
    const char* t = cg_internf("_ae_sst%d", seq++);
    hoist_append_text(gen, cg_internf("AetherSlice %s = {0}; int %s_j = 0; ", t, t));
    fprintf(gen->output, "(");
    emit_slice_temp_set_open(gen, t);
    ASTNode* saved = g_slice_stmt_inner;
    g_slice_stmt_inner = call;
    generate_expression(gen, call);
    g_slice_stmt_inner = saved;
    emit_slice_temp_set_close(gen, t);
    fprintf(gen->output, ")");
    push_scoped_slice_free(gen, t);
}

/* The slice-ownership intrinsics slice_own.c writes into the tree (see the
 * runtime's aether_slice_take, _copy, _release, _set and _grow1). Returns 0
 * for a name that is none of them. */
/* Does the place `a` index a slice or an array on its way (`rows[k]`,
 * `hs[k].tags`), a bounds check that may panic? */
static int place_has_index(const ASTNode* a) {
    for (; a && (a->type == AST_MEMBER_ACCESS || a->type == AST_ARRAY_ACCESS) && a->child_count > 0;
         a = a->children[0])
        if (a->type == AST_ARRAY_ACCESS) return 1;
    return 0;
}

/* May making the value `v` run code that grows, binds again or frees the
 * slice a store's place indexes: does it call anything (a function, a
 * closure, an ask)? Slice ownership's own intrinsics only read or count. */
static int value_may_move_place(const ASTNode* v) {
    if (!v) return 0;
    if (v->type == AST_SEND_ASK || v->type == AST_CLOSURE) return v->type == AST_SEND_ASK;
    if (v->type == AST_FUNCTION_CALL && !(v->value && strncmp(v->value, "__slice_", 8) == 0))
        return 1;
    for (int i = 0; i < v->child_count; i++)
        if (value_may_move_place(v->children[i])) return 1;
    return 0;
}

/* The place `a` an intrinsic takes the address of, as the place it is: a
 * module-level slice `var` named there is the var itself, not a read of it
 * (emit_module_slice_read). */
static void emit_slice_place(CodeGenerator* gen, ASTNode* a) {
    int saved = gen->generating_lvalue;
    gen->generating_lvalue = 1;
    generate_expression(gen, a);
    gen->generating_lvalue = saved;
}

static int emit_slice_own_intrinsic(CodeGenerator* gen, ASTNode* expr) {
    const char* f = expr->value;
    FILE* o = gen->output;
    ASTNode* a = expr->child_count > 0 ? expr->children[0] : NULL;
    if (!a) return 0;
    Type* st = type_is_slice(a->node_type) ? a->node_type : expr->node_type;
    Type* et = st && type_is_slice(st) ? st->element_type : NULL;
    /* #3568: a module-level slice `var` is taken out, as stored into, under
     * its lock (aether_slice_var_take_out). */
    int gvar = module_slice_var_read(gen, a);
    if (strcmp(f, "__slice_take") == 0 && expr->child_count == 1) {
        if (gvar) {
            fprintf(o, "aether_slice_var_take_out(&%s, &%s)", a->value,
                    module_string_var_lock(a->value));
            return 1;
        }
        fprintf(o, "aether_slice_take((AetherSlice*)&(");
        emit_slice_place(gen, a);
        fprintf(o, "))");
        return 1;
    }
    if (strcmp(f, "__slice_lend") == 0 && expr->child_count == 1) {
        fprintf(o, "aether_slice_lend(");
        generate_expression(gen, a);
        fprintf(o, ")");
        return 1;
    }
    /* #3568: a copy for a place to hold, with a reference of its own. */
    if (strcmp(f, "__slice_copy") == 0 && expr->child_count == 1) {
        fprintf(o, "aether_slice_copy(");
        generate_expression(gen, a);
        fprintf(o, ")");
        return 1;
    }
    /* #3568: a pattern's slice taking a reference of its own, in place. */
    if (strcmp(f, "__slice_hold") == 0 && expr->child_count == 1) {
        fprintf(o, "aether_slice_retain(");
        generate_expression(gen, a);
        fprintf(o, ")");
        return 1;
    }
    if (strcmp(f, "__slice_drop") == 0 && expr->child_count == 1) {
        fprintf(o, "aether_slice_release((AetherSlice*)&(");
        emit_slice_place(gen, a);
        fprintf(o, "))");
        return 1;
    }
    if ((strcmp(f, "__slice_set") == 0 || strcmp(f, "__slice_set_shared") == 0) &&
        expr->child_count == 2) {
        const char* set = strcmp(f, "__slice_set") == 0 ? "aether_slice_set" : "aether_slice_set_shared";
        /* --null-check: the place's check may panic as an index's may. */
        if (hoist_ready(gen) && (place_has_index(a) || gen->null_check)) {
            /* #3568: C orders a call's arguments as it likes, and a value
             * made before the place's bounds check panicked was held by
             * nothing (a leak of `rows[k] = mk(2)` on a slice too short).
             * A value that runs no code that could move the place (no call)
             * is stored after the place is taken, its bounds checked, as a
             * string or a struct element's store is. One that may (a call:
             * a closure appending to the very slice, which moves its
             * buffer) is made first, journaled so a panic in the place's
             * check gives it back, and the place is taken after it, where
             * the element then is: taken before, the store went through a
             * pointer into the buffer the growth had left. */
            /* A whole store (`slice_store`, the `=` it stands in for left
             * out) writes the element through the place it took here. */
            const char* whole =
                annotation_has_marker(expr->annotation, "slice_store") ? "*%s = " : "";
            TempSeq s;
            seq_open(gen, &s);
            if (value_may_move_place(expr->children[1])) {
                const char* v = seq_let(gen, &s, "AetherSlice", "_ae_ssv");
                emit_kept_slice(gen, a, expr->children[1], st);
                seq_next(gen, &s);
                /* #3787: journaled when it holds a reference, by its mark. */
                const char* vt = seq_let(gen, &s, "int", cg_internf("%s_j", v));
                fprintf(o, "aether_slice_journal((const void*)&%s, %s, aether_slice_release_at)", v, v);
                seq_next(gen, &s);
                const char* p = seq_let(gen, &s, "AetherSlice*", "_ae_ssp");
                fprintf(o, "(AetherSlice*)&(");
                emit_slice_place(gen, a);
                fprintf(o, ")");
                seq_next(gen, &s);
                fprintf(o, "aether_unwind_forget_tok(%s, (const void*)&%s)", vt, v);
                seq_next(gen, &s);
                fprintf(o, whole, p);
                fprintf(o, "%s(%s, %s)", set, p, v);
                seq_close(gen, &s);
                return 1;
            }
            const char* p = seq_let(gen, &s, "AetherSlice*", "_ae_ssp");
            fprintf(o, "(AetherSlice*)&(");
            emit_slice_place(gen, a);
            fprintf(o, ")");
            seq_next(gen, &s);
            fprintf(o, whole, p);
            fprintf(o, "%s(%s, ", set, p);
            emit_kept_slice(gen, a, expr->children[1], st);
            fprintf(o, ")");
            seq_close(gen, &s);
            return 1;
        }
        /* #3787: a local journaled by its value's mark is journaled by the
         * store that brings it its first counted value. */
        const char* j = strcmp(f, "__slice_set") == 0 ? slice_place_store_journal(gen, a) : NULL;
        if (strcmp(f, "__slice_set") == 0 && !place_has_index(a)) {
            g_literal_store = expr->children[1];
            g_literal_place = a;
        }
        if (j) {
            const char* e1 = strchr(j, ':');
            const char* e2 = e1 ? strchr(e1 + 1, ':') : NULL;
            if (e1 && e2) {
                fprintf(o, "aether_slice_set_journal((AetherSlice*)&(");
                emit_slice_place(gen, a);
                fprintf(o, "), ");
                emit_kept_slice(gen, a, expr->children[1], st);
                fprintf(o, ", &%.*s, (const void*)%.*s, %s)", (int)(e1 - j), j,
                        (int)(e2 - e1 - 1), e1 + 1, e2 + 1);
                g_literal_store = NULL;
                return 1;
            }
        }
        fprintf(o, "%s((AetherSlice*)&(", set);
        emit_slice_place(gen, a);
        fprintf(o, "), ");
        emit_kept_slice(gen, a, expr->children[1], st);
        g_literal_store = NULL;
        fprintf(o, ")");
        return 1;
    }
    if (!et) return 0;
    const char* ect = get_c_type(et);
    if (strcmp(f, "__slice_push") == 0 && expr->child_count == 2) {
        /* `v` taken first (it may read the slice, whose storage the growth
         * may move), then the place grown in place, then `v` stored into the
         * new, zeroed last element, as append does. */
        TempSeq s;
        seq_open(gen, &s);
        const char* v = seq_let(gen, &s, ect, "_ae_puv");
        emit_value_take(gen, expr->children[1], et);
        seq_next(gen, &s);
        /* #4294: pushed onto a slice an actor's state holds. */
        const char* in = place_keep(gen, a);
        if (!in) in = place_keep(gen, expr);
        const char* keep = in ? own_keep_call(gen, et, v, in) : NULL;
        if (keep) {
            fprintf(o, "%s", keep);
            seq_next(gen, &s);
        }
        if (gvar) {
            /* #3568: a module-level slice `var` grows a reference taken
             * under its lock (a copy, the buffer being shared with the
             * var), stored back under it; the store releases what the var
             * held. Grown in place, the var's buffer moved under a reader
             * that had taken it. */
            const char* lk = module_string_var_lock(a->value);
            const char* g = seq_let(gen, &s, "AetherSlice", "_ae_pug");
            fprintf(o, "aether_slice_var_take(&%s, &%s)", a->value, lk);
            seq_next(gen, &s);
            fprintf(o, "%s = aether_slice_grow1(%s, sizeof(%s), %s, 1, ", g, g, ect,
                    own_slice_ops(gen, st));
            emit_slice_diag_file(gen, expr);
            fprintf(o, ", %d)", expr->line);
            seq_next(gen, &s);
            fprintf(o, "((%s*)%s.ptr)[%s.len - 1] = %s", ect, g, g, v);
            seq_next(gen, &s);
            fprintf(o, "aether_slice_var_store(&%s, &%s, %s)", a->value, lk, g);
            seq_close(gen, &s);
            return 1;
        }
        const char* p = seq_let(gen, &s, "AetherSlice*", "_ae_pup");
        fprintf(o, "(AetherSlice*)&(");
        emit_slice_place(gen, a);
        fprintf(o, ")");
        seq_next(gen, &s);
        /* #3568: a place that holds no reference of its own takes one, so
         * the growth copies (slice_own's `slice_push_copy`). */
        int copy = annotation_has_marker(expr->annotation, "slice_push_copy");
        if (copy) {
            fprintf(o, "aether_slice_retain(*%s)", p);
            seq_next(gen, &s);
        }
        const char* e = seq_let(gen, &s, cg_internf("%s*", ect), "_ae_pue");
        fprintf(o, "(%s*)aether_slice_push_at(%s, sizeof(%s), %s, %d, ", ect, p, ect,
                own_slice_ops(gen, st), copy);
        emit_slice_diag_file(gen, expr);
        fprintf(o, ", %d)", expr->line);
        seq_next(gen, &s);
        fprintf(o, "*%s = %s", e, v);
        /* #3568: a store into the slice's element publishes what it stores
         * (shared_place in slice_own.c, store_publishes for a string). */
        const char* pub = own_publish_call(gen, et, cg_internf("(*%s)", e));
        if (pub) {
            seq_next(gen, &s);
            fprintf(o, "%s", pub);
        }
        seq_close(gen, &s);
        return 1;
    }
    return 0;
}

/* --- Deep constants (#3574) -------------------------------------------------
 *
 * A file-scope constant's or module variable's initializer is C's: a
 * constant expression, which takes no temporary, so neither the depth marks
 * nor emit_chain_by_links can cut it, and a long chain of one nested its C
 * a level a link (1000 comparisons were 1000 brackets, 1000 shifts 3999).
 * Such an initializer is a constant by the language's rule, so past
 * CONST_FOLD_NESTING levels the compiler computes it, as the C would
 * (the C types of the operands, their promotions and usual arithmetic
 * conversions, -fwrapv's wrapping; `/`, `%`, `<<` and `>>` by #3524's
 * rules, as emit_int_edge_op writes them in a constant), and writes the
 * value. Anything it does not compute (a string, a struct, a call, a value
 * with no C literal) is written as before. */
#define CONST_FOLD_NESTING 32

typedef enum { CV_I32, CV_U32, CV_I64, CV_U64, CV_F32, CV_F64 } CvKind;

typedef struct {
    CvKind k;
    unsigned long long b;   /* an integer's bits, two's complement */
    double f;               /* a float's value */
} CVal;

static int cv_is_float(CvKind k) {
    return k == CV_F32 || k == CV_F64;
}

static int cv_is_signed(CvKind k) {
    return k == CV_I32 || k == CV_I64;
}

static int cv_bits(CvKind k) {
    return k == CV_I64 || k == CV_U64 ? 64 : 32;
}

/* `v` held in its kind's width. */
static CVal cv_norm(CVal v) {
    switch (v.k) {
        case CV_I32: v.b = (unsigned long long)(long long)(int)(unsigned int)v.b; break;
        case CV_U32: v.b = (unsigned int)v.b; break;
        case CV_F32: v.f = (float)v.f; break;
        default: break;
    }
    return v;
}

static long long cv_signed(CVal v) {
    return v.k == CV_I32 ? (long long)(int)(unsigned int)v.b : (long long)v.b;
}

/* The value as a double, as C converts it. */
static double cv_as_double(CVal v) {
    if (cv_is_float(v.k)) return v.f;
    if (cv_is_signed(v.k)) return (double)cv_signed(v);
    return v.k == CV_U32 ? (double)(unsigned int)v.b : (double)v.b;
}

/* `v` converted to kind `k`, as C converts between arithmetic types. 0 for
 * a float out of an integer's range or NaN, which C leaves undefined. */
static int cv_convert(CVal v, CvKind k, CVal* out) {
    CVal r;
    r.k = k;
    r.b = 0;
    r.f = 0;
    if (cv_is_float(k)) {
        r.f = cv_as_double(v);
    } else if (cv_is_float(v.k)) {
        double d = v.f;
        double lo = k == CV_I32 ? -2147483648.0 : k == CV_I64 ? -9223372036854775808.0 : 0.0;
        double hi = k == CV_I32 ? 2147483648.0 : k == CV_U32 ? 4294967296.0
                  : k == CV_I64 ? 9223372036854775808.0 : 18446744073709551616.0;
        if (!(d > lo - 1.0 && d < hi)) return 0;
        r.b = cv_is_signed(k) ? (unsigned long long)(long long)d : (unsigned long long)d;
    } else {
        r.b = cv_is_signed(v.k) ? (unsigned long long)cv_signed(v) : v.b;
    }
    *out = cv_norm(r);
    return 1;
}

/* The kind an operand of Aether type `t` has in the C, after C's integer
 * promotions, and the bits it keeps first (a byte's 8). 0 for a type the
 * fold does not take. */
static int cv_kind_of(const Type* t, CvKind* k, int* keep_bits) {
    while (t && t->kind == TYPE_ISOLATED) t = t->element_type;
    if (!t) return 0;
    *keep_bits = 0;
    switch (t->kind) {
        case TYPE_INT: case TYPE_ENUM: *k = CV_I32; return 1;
        case TYPE_BOOL: *k = CV_I32; *keep_bits = 1; return 1;
        case TYPE_BYTE: case TYPE_UINT8: *k = CV_I32; *keep_bits = 8; return 1;
        case TYPE_UINT16: *k = CV_I32; *keep_bits = 16; return 1;
        case TYPE_UINT32: *k = CV_U32; return 1;
        case TYPE_INT64: *k = CV_I64; return 1;
        case TYPE_UINT64: *k = CV_U64; return 1;
        case TYPE_FLOAT: *k = CV_F64; return 1;
        case TYPE_FLOAT32: *k = CV_F32; return 1;
        default: return 0;
    }
}

/* `v` stored into C type `t` (a cast, a constant's own type): converted,
 * a narrow type's bits kept, then promoted as an operand of that type is. */
static int cv_store(CVal v, const Type* t, CVal* out) {
    CvKind k;
    int keep;
    if (!cv_kind_of(t, &k, &keep)) return 0;
    if (keep == 1) {
        /* A bool holds whether the value is not zero. */
        out->k = CV_I32;
        out->b = cv_is_float(v.k) ? v.f != 0.0 : v.b != 0;
        out->f = 0;
        return 1;
    }
    CVal r;
    if (!cv_convert(v, keep ? CV_U32 : k, &r)) return 0;
    if (keep) {
        r.b &= (1ULL << keep) - 1;
        r.k = CV_I32;
    }
    *out = r;
    return 1;
}

/* C's usual arithmetic conversions: the kind two promoted operands meet in. */
static CvKind cv_common(CvKind a, CvKind b) {
    if (a == CV_F64 || b == CV_F64) return CV_F64;
    if (a == CV_F32 || b == CV_F32) return CV_F32;
    if (cv_bits(a) == 64 || cv_bits(b) == 64)
        return (a == CV_U64 || b == CV_U64) ? CV_U64 : CV_I64;
    return (a == CV_U32 || b == CV_U32) ? CV_U32 : CV_I32;
}

static int cv_truth(CVal v) {
    return cv_is_float(v.k) ? v.f != 0.0 : v.b != 0;
}

static CVal cv_int(int x) {
    CVal r;
    r.k = CV_I32;
    r.b = (unsigned long long)(long long)x;
    r.f = 0;
    return r;
}

static int cv_eval(CodeGenerator* gen, ASTNode* e, CVal* out, int depth);

static int cv_eval_binary(CodeGenerator* gen, ASTNode* e, CVal* out, int depth) {
    const char* op = e->value;
    CVal l, r;
    if (!op || e->child_count < 2 || !cv_eval(gen, e->children[0], &l, depth + 1) ||
        !cv_eval(gen, e->children[1], &r, depth + 1))
        return 0;
    if (strcmp(op, "&&") == 0) { *out = cv_int(cv_truth(l) && cv_truth(r)); return 1; }
    if (strcmp(op, "||") == 0) { *out = cv_int(cv_truth(l) || cv_truth(r)); return 1; }
    if (strcmp(op, "<<") == 0 || strcmp(op, ">>") == 0) {
        /* #3524: the count masked to the left operand's width; a left shift
         * into the sign bit wraps; `>>` on a signed value keeps the sign. */
        if (cv_is_float(l.k) || cv_is_float(r.k)) return 0;
        int bits = cv_bits(l.k);
        unsigned n = (unsigned)(r.b & (unsigned long long)(bits - 1));
        CVal v = l;
        if (op[0] == '<') {
            v.b = l.b << n;
        } else if (cv_is_signed(l.k)) {
            v.b = (unsigned long long)(cv_signed(l) >> n);
        } else {
            v.b = (l.k == CV_U32 ? (unsigned int)l.b : l.b) >> n;
        }
        *out = cv_norm(v);
        return 1;
    }
    CvKind k = cv_common(l.k, r.k);
    if (!cv_convert(l, k, &l) || !cv_convert(r, k, &r)) return 0;
    int cmp = -2;
    if (strcmp(op, "<") == 0) cmp = 0;
    else if (strcmp(op, "<=") == 0) cmp = 1;
    else if (strcmp(op, ">") == 0) cmp = 2;
    else if (strcmp(op, ">=") == 0) cmp = 3;
    else if (strcmp(op, "==") == 0) cmp = 4;
    else if (strcmp(op, "!=") == 0) cmp = 5;
    if (cmp >= 0) {
        int lt, eq;
        if (cv_is_float(k)) {
            if (l.f != l.f || r.f != r.f) {
                *out = cv_int(cmp == 5);   /* NaN: unordered, only `!=` holds */
                return 1;
            }
            lt = l.f < r.f;
            eq = l.f == r.f;
        } else if (cv_is_signed(k)) {
            lt = cv_signed(l) < cv_signed(r);
            eq = l.b == r.b;
        } else {
            lt = l.b < r.b;
            eq = l.b == r.b;
        }
        int v = cmp == 0 ? lt : cmp == 1 ? (lt || eq) : cmp == 2 ? !(lt || eq)
              : cmp == 3 ? !lt : cmp == 4 ? eq : !eq;
        *out = cv_int(v);
        return 1;
    }
    CVal v;
    v.k = k;
    v.b = 0;
    v.f = 0;
    if (cv_is_float(k)) {
        if (strcmp(op, "+") == 0) v.f = l.f + r.f;
        else if (strcmp(op, "-") == 0) v.f = l.f - r.f;
        else if (strcmp(op, "*") == 0) v.f = l.f * r.f;
        else if (strcmp(op, "/") == 0) v.f = l.f / r.f;
        else if (strcmp(op, "%") == 0) v.f = fmod(l.f, r.f);
        else return 0;
        v = cv_norm(v);
        if (!isfinite(v.f)) return 0;
        *out = v;
        return 1;
    }
    if (strcmp(op, "+") == 0) v.b = l.b + r.b;
    else if (strcmp(op, "-") == 0) v.b = l.b - r.b;
    else if (strcmp(op, "*") == 0) v.b = l.b * r.b;
    else if (strcmp(op, "&") == 0) v.b = l.b & r.b;
    else if (strcmp(op, "|") == 0) v.b = l.b | r.b;
    else if (strcmp(op, "^") == 0) v.b = l.b ^ r.b;
    else if (strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {
        /* #3524: the checker refuses a constant division by zero; the most
         * negative value over -1 is itself, its remainder 0. */
        if (r.b == 0) return 0;
        int quotient = op[0] == '/';
        if (cv_is_signed(k)) {
            long long a = cv_signed(l), d = cv_signed(r);
            long long min = k == CV_I32 ? -2147483647LL - 1 : LLONG_MIN;
            if (d == -1 && a == min) v.b = quotient ? (unsigned long long)a : 0;
            else v.b = (unsigned long long)(quotient ? a / d : a % d);
        } else {
            unsigned long long a = k == CV_U32 ? (unsigned int)l.b : l.b;
            unsigned long long d = k == CV_U32 ? (unsigned int)r.b : r.b;
            v.b = quotient ? a / d : a % d;
        }
    } else {
        return 0;
    }
    *out = cv_norm(v);
    return 1;
}

static int cv_eval(CodeGenerator* gen, ASTNode* e, CVal* out, int depth) {
    if (!e || depth > 4096) return 0;
    CvKind k;
    int keep;
    switch (e->type) {
        case AST_LITERAL: {
            if (!e->value || !cv_kind_of(e->node_type, &k, &keep)) return 0;
            CVal v;
            v.k = k;
            v.b = 0;
            v.f = 0;
            if (e->node_type->kind == TYPE_BOOL) {
                if (strcmp(e->value, "true") == 0) v.b = 1;
                else if (strcmp(e->value, "false") != 0) return 0;
                *out = v;
                return 1;
            }
            if (cv_is_float(k)) {
                char* end = NULL;
                v.f = strtod(e->value, &end);
                if (!end || end == e->value || *end) return 0;
                *out = cv_norm(v);
                return 1;
            }
            const char* s = e->value;
            int neg = 0;
            if (*s == '-') { neg = 1; s++; }
            int base = 10;
            if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
            else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) { base = 8; s += 2; }
            else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; s += 2; }
            if (!*s) return 0;
            errno = 0;
            char* end = NULL;
            unsigned long long m = strtoull(s, &end, base);
            if (errno || !end || *end) return 0;
            v.b = neg ? 0ULL - m : m;
            if (keep) {
                return cv_store(v, e->node_type, out);
            }
            *out = cv_norm(v);
            return 1;
        }
        case AST_IDENTIFIER: {
            /* A constant named: its initializer, as a value of its own type
             * (the identifier case of generate_expression writes it so). */
            ASTNode* cd = e->value ? file_scope_value_const(gen->program, e->value) : NULL;
            CVal v;
            if (!cd || cd->child_count < 1 || !cv_eval(gen, cd->children[0], &v, depth + 1))
                return 0;
            return cv_store(v, cd->node_type, out);
        }
        case AST_UNARY_EXPRESSION: {
            CVal v;
            if (!e->value || e->child_count < 1 || !cv_eval(gen, e->children[0], &v, depth + 1))
                return 0;
            if (strcmp(e->value, "!") == 0) { *out = cv_int(!cv_truth(v)); return 1; }
            if (strcmp(e->value, "-") == 0) {
                if (cv_is_float(v.k)) v.f = -v.f;
                else v.b = 0ULL - v.b;
                *out = cv_norm(v);
                return 1;
            }
            if (strcmp(e->value, "~") == 0 && !cv_is_float(v.k)) {
                v.b = ~v.b;
                *out = cv_norm(v);
                return 1;
            }
            if (strcmp(e->value, "+") == 0) { *out = v; return 1; }
            return 0;
        }
        case AST_BINARY_EXPRESSION:
            return cv_eval_binary(gen, e, out, depth);
        case AST_VALUE_CAST: {
            CVal v;
            if (e->child_count < 1 || !cv_eval(gen, e->children[0], &v, depth + 1)) return 0;
            return cv_store(v, e->node_type, out);
        }
        default:
            return 0;
    }
}

/* How many levels the C of `e` nests, counted up to `cap`: a level a node,
 * but none for a left link of the same flat operator chain (#2071), and the
 * initializer of a constant named, which a constant's initializer writes in
 * its place. */
static int const_nesting(CodeGenerator* gen, ASTNode* e, int cap, int inline_depth) {
    if (!e || cap <= 0) return 0;
    if (e->type == AST_IDENTIFIER) {
        ASTNode* cd = (e->value && inline_depth < 64) ? file_scope_value_const(gen->program, e->value)
                                                      : NULL;
        return cd && cd->child_count > 0
                   ? 2 + const_nesting(gen, cd->children[0], cap - 2, inline_depth + 1) : 0;
    }
    int deepest = 0;
    for (int i = 0; i < e->child_count && deepest < cap; i++) {
        ASTNode* c = e->children[i];
        if (!c) continue;
        int flat = e->type == AST_BINARY_EXPRESSION && i == 0 && c->type == AST_BINARY_EXPRESSION &&
                   left_operand_is_chain_link(e) &&
                   !int_edge_op_applies(gen, e->value, c->node_type, e->children[1], e->node_type);
        int d = (flat ? 0 : 1) + const_nesting(gen, c, cap - (flat ? 0 : 1), inline_depth);
        if (d > deepest) deepest = d;
    }
    return deepest;
}

/* A constant's initializer `e` nested past CONST_FOLD_NESTING, written as
 * its value (the section above). 0, having written nothing, for any other
 * expression, or one the fold does not compute. */
static int emit_deep_const(CodeGenerator* gen, ASTNode* e) {
    if (!gen->in_const_init || !e || e->type == AST_LITERAL ||
        const_nesting(gen, e, CONST_FOLD_NESTING + 1, 0) <= CONST_FOLD_NESTING)
        return 0;
    CVal v;
    if (!cv_eval(gen, e, &v, 0)) return 0;
    FILE* o = gen->output;
    switch (v.k) {
        case CV_I32: {
            int x = (int)(unsigned int)v.b;
            if (x == INT_MIN) fprintf(o, "(-2147483647 - 1)");
            else if (x < 0) fprintf(o, "(%d)", x);
            else fprintf(o, "%d", x);
            return 1;
        }
        case CV_U32: fprintf(o, "%uU", (unsigned int)v.b); return 1;
        case CV_I64: {
            long long x = (long long)v.b;
            if (x == LLONG_MIN) fprintf(o, "(-9223372036854775807LL - 1)");
            else if (x < 0) fprintf(o, "(%lldLL)", x);
            else fprintf(o, "%lldLL", x);
            return 1;
        }
        case CV_U64: fprintf(o, "%lluULL", v.b); return 1;
        case CV_F32: case CV_F64: {
            char buf[64];
            snprintf(buf, sizeof(buf), v.k == CV_F32 ? "%.9g" : "%.17g", v.f);
            if (!strpbrk(buf, ".eE")) strcat(buf, ".0");
            fprintf(o, "(%s%s)", buf, v.k == CV_F32 ? "f" : "");
            return 1;
        }
    }
    return 0;
}

/* The slice `value` for `place`, what it holds of storage the place outlives
 * copied (place_keep). The value comes first: a literal in it is named as it
 * is written. */
static void emit_kept_slice(CodeGenerator* gen, ASTNode* place, ASTNode* value, Type* st) {
    int all = st && place_outlives_handler(gen, place);
    int some = !all && st && annotation_has_marker(place->annotation, "frame_keep");
    if (!all && !some) {
        generate_expression(gen, value);
        return;
    }
    TempSeq s;
    const char* close = NULL;
    if (all) {
        fprintf(gen->output, "%s", own_kept_slice(gen, st, "NULL", &close));
        generate_expression(gen, value);
        fprintf(gen->output, "%s", close);
        return;
    }
    seq_open(gen, &s);
    const char* v = seq_let(gen, &s, "AetherSlice", "_ae_kv");
    generate_expression(gen, value);
    seq_next(gen, &s);
    const char* in = keep_spans(gen, place);
    if (in) {
        const char* open = own_kept_slice(gen, st, in, &close);
        fprintf(gen->output, "%s%s%s", open, v, close);
    } else {
        fprintf(gen->output, "%s", v);
    }
    seq_close(gen, &s);
}

/* #4300: the value of a `match` arm or an `or` block, which views arrays of
 * the arm's own block (`arm_keep`): copied there, before the block ends. */
static int emit_arm_value(CodeGenerator* gen, ASTNode* expr, Type* take) {
    static const ASTNode* open = NULL;
    Type* t = take ? take : expr->node_type;
    if (expr == open || !annotation_has_marker(expr->annotation, "arm_keep") ||
        !own_holds_slice(gen, t) || type_is_sized_array(t)) return 0;
    const ASTNode* outer = open;
    TempSeq s;
    seq_open(gen, &s);
    const char* v = seq_let(gen, &s, get_c_type(t), "_ae_av");
    open = expr;
    const char* sname = take ? struct_owning_strings(gen, take) : NULL;
    if (sname) emit_struct_take(gen, expr, sname, NULL);
    else if (take) emit_composite_take(gen, expr, take);
    else generate_expression(gen, expr);
    open = outer;
    const char* in = keep_spans(gen, expr);
    if (in) {
        seq_next(gen, &s);
        fprintf(gen->output, "%s", own_keep_call(gen, t, v, in));
    }
    seq_next(gen, &s);
    fprintf(gen->output, "%s", v);
    seq_close(gen, &s);
    return 1;
}

/* The same for a value of type `t` a place takes (emit_composite_take,
 * emit_struct_take). */
int emit_arm_take(CodeGenerator* gen, ASTNode* expr, Type* t) {
    return expr && expr->annotation && own_type_owns(gen, t) && emit_arm_value(gen, expr, t);
}

void generate_expression(CodeGenerator* gen, ASTNode* expr) {
    if (!expr) return;
    if (expr->annotation && emit_arm_value(gen, expr, NULL)) return;

    /* #4083: a default argument filled into a call is its function's: the
     * externs it calls and the module globals it reads are those of the
     * file the function was written in, as in that function's body. */
    if (expr->default_arg) {
        const char* was = gen->current_origin_module;
        const char* in = expr->origin_module;
        if (!(was == in || (was && in && strcmp(was, in) == 0))) {
            gen->current_origin_module = in;
            generate_expression(gen, expr);
            gen->current_origin_module = was;
            return;
        }
    }

    /* #3574: a deep constant initializer, written as its value. */
    if (emit_deep_const(gen, expr)) return;

    /* A call is no place a store writes into: inside a store target it is
     * read (generate_read). */
    if (gen->generating_lvalue && expr->type == AST_FUNCTION_CALL) {
        generate_read(gen, expr);
        return;
    }

    /* #3568: a call's fresh slice read in place is held to its statement's
     * end (slice_own.c's `slice_stmt_temp`). A call already evaluated
     * ahead (`f()[f().len - 1]`: the indexed call runs before the index's)
     * was held when it ran, and is read here as the temporary it went into
     * (order_lookup, below); a second statement temporary would hold the
     * same reference again, and both were released. */
    if ((expr->type == AST_FUNCTION_CALL || expr->type == AST_SEND_ASK || expr->type == AST_OR_ELSE ||
         expr->type == AST_NULL_COALESCE || expr->type == AST_TUPLE_UNWRAP ||
         expr->type == AST_IF_EXPRESSION) &&
        expr != g_slice_stmt_inner && expr != g_ctl_emitting &&
        annotation_has_marker(expr->annotation, "slice_stmt_temp") && hoist_ready(gen) &&
        !order_bound(expr)) {
        emit_slice_stmt_temp(gen, expr);
        return;
    }

    codegen_note_diag_pos(expr);

    /* #2894: a call returning an array, used as an array (indexed, passed,
     * thrown away), is held in a temporary of its result struct until its
     * statement is done; its block releases the elements on every exit, and
     * a statement run again releases the ones before. */
    if (array_value_in_struct(expr) && is_sized_array_param(expr->node_type) &&
        gen->array_raw != expr && expr != g_ctl_emitting && hoist_ready(gen)) {
        static int act_seq = 0;
        Type* at = expr->node_type;
        int owns = own_type_owns(gen, at);
        const char* t = cg_internf("_ae_act%d", act_seq++);
        hoist_append_text(gen, cg_internf("%s %s = {0}; ", c_result_type(at), t));
        fprintf(gen->output, "(");
        if (owns)
            fprintf(gen->output, "aether_unwind_track((const void*)%s.a, %s), %s((%s*)%s.a), ", t,
                    own_fn(gen, at, "drop_unwind"), own_fn(gen, at, "drop"),
                    get_c_type(at->element_type), t);
        fprintf(gen->output, "%s = ", t);
        generate_array_raw(gen, expr);
        fprintf(gen->output, ", %s.a)", t);
        if (owns) push_own_drop_carrier(gen, cg_internf("%s.a", t), at, 0, 0);
        return;
    }

    /* #2478: an operand already evaluated into a temp, in source order. */
    if (g_order_count > 0) {
        const char* sub = order_lookup(expr);
        if (sub) {
            fprintf(gen->output, "%s", sub);
            return;
        }
    }
    /* #2765, #2798: a construct run ahead of its statement is its
     * temporary, before any wrap: the wrap's temporaries would hold what it
     * already evaluated, and go unused. */
    {
        const char* done = ctl_lookup(expr);
        if (done) {
            /* An `or` or a propagating `!` whose struct the statement holds
             * in a temporary of its own moves into that. */
            const char* temp = stmt_struct_temp_of(expr);
            if (temp) fprintf(gen->output, "(%s = %s)", temp, done);
            else fprintf(gen->output, "%s", done);
            return;
        }
    }
    /* A call that may leave through a function further out. */
    if (expr->type == AST_FUNCTION_CALL && g_from_call != expr && call_may_return_from(expr)) {
        emit_from_call(gen, expr);
        return;
    }
    /* The call of fields read ahead and handed to it: once it is written,
     * an exit no longer frees them (order_handover_done). */
    if (g_handover_count > 0 && expr != g_handover_call_emitting && order_handover_pending(expr)) {
        const ASTNode* saved = g_handover_call_emitting;
        g_handover_call_emitting = expr;
        generate_expression(gen, expr);
        g_handover_call_emitting = saved;
        order_handover_done(gen, expr);
        return;
    }
    if (expr != g_order_emitting && emit_in_operand_order(gen, expr)) return;
    if (emit_chain_by_links(gen, expr)) return;   /* #3574 */

    /* #2619: a string a call may hand back from a struct temporary is
     * copied here, so it outlives the temporary (call_returns_view_of_temp,
     * which is_heap_string_expr counts as a fresh heap string). Once: a call
     * an enclosing wrap hoisted was copied where the hoist evaluated it, and
     * copied again where it is passed, the second copy leaked. */
    if (expr->type == AST_FUNCTION_CALL && g_view_copy_wrapping != expr &&
        !arg_drain_lookup(expr) && call_returns_view_of_temp(gen, expr)) {
        const ASTNode* saved = g_view_copy_wrapping;
        g_view_copy_wrapping = expr;
        fprintf(gen->output, "aether_uniform_heap_str((const char*)(");
        generate_expression(gen, expr);
        fprintf(gen->output, "), 0)");
        g_view_copy_wrapping = saved;
        return;
    }
    /* #2619: the same for each string position of a tuple. */
    if (expr->type == AST_FUNCTION_CALL && g_view_copy_wrapping != expr &&
        call_returns_tuple_view_of_temp(gen, expr)) {
        static int vt_seq = 0;
        int id = vt_seq++;
        const ASTNode* saved = g_view_copy_wrapping;
        g_view_copy_wrapping = expr;
        Type* tt = expr->node_type;
        TempSeq s;
        seq_open(gen, &s);
        seq_let_named(gen, &s, get_c_type(tt), cg_internf("_ae_vt%d", id));
        generate_expression(gen, expr);
        for (int j = 0; j < tt->tuple_count; j++) {
            if (!tt->tuple_types[j] || tt->tuple_types[j]->kind != TYPE_STRING) continue;
            seq_next(gen, &s);
            fprintf(gen->output, "_ae_vt%d._%d = aether_uniform_heap_str((const char*)(_ae_vt%d._%d), %d)",
                    id, j, id, j, tuple_call_returns_heap_at(gen, expr, j) ? 1 : 0);
        }
        seq_next(gen, &s);
        fprintf(gen->output, "_ae_vt%d", id);
        seq_close(gen, &s);
        g_view_copy_wrapping = saved;
        return;
    }

    /* #1286: a `T*` from C, read as a `T[]`, becomes an unbounded view. */
    if (g_slice_view_wrapping != expr && expr_is_c_view_of_slice(gen, expr) &&
        !arg_drain_lookup(expr)) {
        const ASTNode* saved = g_slice_view_wrapping;
        g_slice_view_wrapping = expr;
        fprintf(gen->output, "aether_slice_view((void*)(");
        generate_expression(gen, expr);
        fprintf(gen->output, "))");
        g_slice_view_wrapping = saved;
        return;
    }

    if (g_stmt_temp_count > 0 && g_stmt_temp_wrapping != expr && expr != g_ctl_emitting) {
        for (int i = 0; i < g_stmt_temp_count; i++) {
            if (g_stmt_temp_nodes[i] != expr) continue;
            const ASTNode* saved = g_stmt_temp_wrapping;
            g_stmt_temp_wrapping = expr;
            fprintf(gen->output, "(%s = ", g_stmt_temp_names[i]);
            /* An `if` the call borrows takes each branch (#3006). */
            if (expr->type == AST_IF_EXPRESSION)
                emit_struct_take(gen, expr, struct_owning_strings(gen, expr->node_type), NULL);
            else
                generate_expression(gen, expr);
            fprintf(gen->output, ")");
            g_stmt_temp_wrapping = saved;
            return;
        }
    }

    /* Argument-temp lifetime substitution. If this AST_FUNCTION_CALL
     * node has been hoisted by a parent-call wrap (see
     * arg_drain_register at the AST_FUNCTION_CALL fallthrough below),
     * emit the temp name instead of re-evaluating the call. Keeps
     * the parent's call site syntactically intact while the temp's
     * lifetime is managed by the wrap. */
    /* A closure cell's value held for a call (#2755) is an identifier, and
     * a string held for one (string_arg_held) is a place: an identifier, a
     * field or an element, which the call reads through its hold rather
     * than evaluating the place again. An `if` giving a fresh value is
     * taken into one (#3006). */
    /* Any node the wrap took, whatever its kind: the table holds only the
     * arguments it chose, filled before they were bound. A list of kinds
     * here missed an ask's reply, which was then asked for a second time
     * and leaked (#3165). */
    if (g_arg_drain_count > 0) {
        const char* sub = arg_drain_lookup(expr);
        if (sub) {
            fprintf(gen->output, "%s", sub);
            return;
        }
    }

    switch (expr->type) {
        case AST_MATCH_STATEMENT:   /* #2993: a `match` used as an operand */
            emit_match_operand(gen, expr);
            break;

        case AST_TUPLE_LITERAL: {
            /* #3003: a tuple literal is its tuple type's compound literal,
             * each element as its slot takes it (wrapped into an optional
             * or a sum slot). It was its elements' text run together,
             * `(5, "z")` as `5("z")`. */
            Type* tt = expr->node_type;
            if (!tt || tt->kind != TYPE_TUPLE || !tt->tuple_types) {
                fprintf(gen->output, "(");
                for (int i = 0; i < expr->child_count; i++) {
                    if (i) fprintf(gen->output, ", ");
                    generate_expression(gen, expr->children[i]);
                }
                fprintf(gen->output, ")");
                break;
            }
            if (tuple_type_has_array(tt)) {
                emit_tuple_with_arrays(gen, expr, tt);
                break;
            }
            fprintf(gen->output, "(%s){ ", get_c_type(tt));
            for (int i = 0; i < expr->child_count; i++) {
                ASTNode* el = expr->children[i];
                Type* et = i < tt->tuple_count ? tt->tuple_types[i] : NULL;
                if (i) fprintf(gen->output, ", ");
                if (et && et->kind == TYPE_OPTIONAL && needs_optional_coerce(el, et))
                    emit_optional_coerced(gen, el, et);
                else if (et && et->kind == TYPE_SUM && needs_sum_coerce(el, et))
                    emit_sum_coerced(gen, el, et);
                else
                    generate_expression(gen, el);
            }
            fprintf(gen->output, " }");
            break;
        }

        case AST_LITERAL:
            if (expr->node_type && expr->node_type->kind == TYPE_STRING) {
                emit_string_literal_node(gen, expr);
            } else if (expr->node_type && expr->node_type->kind == TYPE_DURATION) {
                fprintf(gen->output, "%lldLL", parse_duration_literal_ns(expr->value));
            } else if (expr->node_type && expr->node_type->kind == TYPE_FLOAT32) {
                /* #2151: a literal typed f32 (it stood beside an f32 operand)
                 * is a C float constant, so the operation is a float one.
                 * `0.5f` for a decimal spelling; an integer spelling cannot
                 * take the suffix, so it is cast. */
                if (strpbrk(expr->value, ".eE"))
                    fprintf(gen->output, "%sf", expr->value);
                else
                    fprintf(gen->output, "((float)%s)", expr->value);
            } else {
                /* Numeric literals: translate 0o / 0b prefixes that C
                 * doesn't accept and suffix a decimal past LLONG_MAX;
                 * everything else passes through unchanged. */
                fprintf(gen->output, "%s", translate_integer_literal(expr->value));
            }
            break;

        case AST_NULL_LITERAL:
            /* #3062: `null` in a closure slot (slice_coerce_slot gives it
             * the slot's type) is the empty closure: no function, no env. */
            if (expr->node_type && expr->node_type->kind == TYPE_FUNCTION &&
                !expr->node_type->is_fnptr)
                fprintf(gen->output, "((_AeClosure){ 0 })");
            else
                fprintf(gen->output, "NULL");
            break;

        case AST_HEAP_NEW: {
            /* heap.new(T) — zero-init heap allocation of a POD struct,
             * yielding `*T`. calloc guarantees the zero-init the safety
             * review (issue #564, H5) requires: with no string fields
             * (enforced POD-only by the typechecker), calloc keeps every
             * scalar / ptr / array field a clean zero. Cast to T* so member
             * access (`p.field`) and `heap.free(p)` see the right type. */
            /* #1860: the struct name is on the node itself (the parser puts
             * it there), so use it whenever the inferred pointer type is not
             * available — which is exactly the `return heap.new(T)` case
             * outside main, where the node's type never got resolved. Falling
             * back to "void" emitted `calloc(1, sizeof(void))`: a ONE BYTE
             * allocation for the whole struct. Every field write then ran past
             * the end of it; the reported string leak was the visible symptom
             * of that. */
            const char* struct_c = NULL;
            if (expr->node_type && expr->node_type->kind == TYPE_PTR &&
                expr->node_type->element_type) {
                struct_c = get_c_type(expr->node_type->element_type);
            }
            if ((!struct_c || strcmp(struct_c, "void") == 0) && expr->value) {
                struct_c = expr->value;
            }
            if (!struct_c || strcmp(struct_c, "void") == 0) {
                /* Never silently allocate one byte and call it a struct. */
                aether_error_full(
                    "heap.new: cannot determine the struct type to allocate",
                    expr->line, expr->column,
                    "name the struct explicitly, e.g. heap.new(MyStruct)",
                    "in heap.new", AETHER_ERR_NONE);
                struct_c = "void";
            }
            fprintf(gen->output, "((%s*)_aether_alloc(sizeof(%s), 1, \"out of memory in heap.new\"))",
                    struct_c, struct_c);
            break;
        }

        case AST_OR_ELSE: {
            /* #913: `fallible or handler`. Evaluate the (value, err) tuple
             * once; on a non-empty error slot run the handler, else yield the
             * value. A block handler runs its statements (with `err` bound) and
             * is expected to exit (return/break/…) — matching the codebase's
             * block-body convention; a bare expression handler is the default
             * value. Single-eval through a temporary (#2765: see below for
             * the forms). */
            if (expr->child_count < 2) break;
            ASTNode* fallible = expr->children[0];
            ASTNode* handler = expr->children[1];
            Type* tup = fallible->node_type;
            if (!tup || tup->kind != TYPE_TUPLE || tup->tuple_count < 2 ||
                !tup->tuple_types[0]) {
                generate_expression(gen, fallible);   // malformed; already flagged
                break;
            }
            /* #2765: done ahead of its statement (emit_control_prelude). */
            const char* done = ctl_lookup(expr);
            if (done) {
                fprintf(gen->output, "%s", done);
                break;
            }
            const char* tuple_c = get_c_type(tup);
            /* An array is held in its result struct (c_result_type). */
            const char* val_c = c_result_type(tup->tuple_types[0]);
            int err_idx = tup->tuple_count - 1;
            static int oe_counter = 0;
            int id = oe_counter++;
            /* The trailing error slot is discarded on BOTH paths — on the
             * error path the handler consumes it (as `err`) then it is
             * dead; on the success path it is the `""` success sentinel.
             * When the fallible's error position is classified HEAP, every
             * return (both paths) hands the caller one reference
             * (emit_tuple_return_position), released here. When the error
             * position is NON-heap (e.g. `string.to_long`'s raw literal
             * "invalid long"), the slot is not the caller's and must NOT be
             * freed, so gate the free on the SAME static classification the
             * `v, e = f()` destructure site uses for `e`, keeping the two
             * forms consistent. */
            int err_slot_heap = or_fallible_error_slot_is_heap(gen, fallible);
            /* The value is the caller's own on both paths (R3), whatever its
             * type (own_part_owns): the success value moved out of the tuple
             * the call or ask handed over, or a reference taken where the
             * operand is a place (`t or d`); the failed value given back; the
             * handler's value taken as a place takes one (a fresh one moved
             * in, a held one retained). value_handed_over says so to what
             * receives it. Only strings had this rule, and the handler's was
             * counted as fresh when a local held it: `a = f() or d` freed
             * `d`'s string twice, and every struct, sum, optional, closure,
             * slice and array through an `or` leaked. */
            Type* vt = tup->tuple_types[0];
            int fresh = tuple_operand_handed_over(fallible) &&
                        (vt->kind != TYPE_STRING || or_fallible_value_slot_is_heap(gen, fallible));
            int owns = own_part_owns(gen, vt);
            if (handler->type != AST_BLOCK) {
                /* #2765: a handler that is an expression makes the whole
                 * `or` one: a sequence of temporaries, either path a
                 * conditional. A block handler holds statements (and may
                 * leave the function), so it stays a statement expression. */
                TempSeq s;
                seq_open(gen, &s);
                const char* oe = cg_internf("_ae_g_oe%d", id);
                const char* oer = cg_internf("_ae_oer%d", id);
                seq_let_named(gen, &s, tuple_c, oe);
                generate_expression(gen, fallible);
                seq_next(gen, &s);
                seq_decl(gen, &s, val_c, oer);
                const char* slot = cg_internf("%s._0", oe);
                fprintf(gen->output, "(%s._%d && aether_string_data((const void*)%s._%d)[0]) ? (%s = ",
                        oe, err_idx, oe, err_idx, oer);
                emit_result_value_take(gen, handler, vt);
                if (owns && fresh) fprintf(gen->output, ", %s", own_drop_expr(gen, vt, slot));
                if (err_slot_heap)
                    fprintf(gen->output, ", aether_heap_str_free((void*)%s._%d)", oe, err_idx);
                fprintf(gen->output, ", (void)0) : (");
                emit_result_slot_out(gen, vt, oer, slot, owns && !fresh);
                if (err_slot_heap)
                    fprintf(gen->output, ", aether_heap_str_free((void*)%s._%d)", oe, err_idx);
                fprintf(gen->output, ", (void)0)");
                seq_next(gen, &s);
                fprintf(gen->output, "%s", oer);
                seq_close(gen, &s);
                break;
            }
            /* #2765, #2798: as statements ahead of the statement
             * (emit_control_prelude), a statement expression where that
             * cannot be done. */
            int as_stmts = g_ctl_emitting == expr;
            if (as_stmts) {
                hoist_declare(gen, tuple_c, cg_internf("_ae_g_oe%d", id));
                hoist_declare(gen, val_c, cg_internf("_ae_oer%d", id));
                print_indent(gen);
                fprintf(gen->output, "_ae_g_oe%d = ", id);
            } else {
                fprintf(gen->output, "({ %s _ae_g_oe%d = ", tuple_c, id);
            }
            generate_expression(gen, fallible);
            /* "Is this an error" is "is the error slot non-empty", and the
             * slot holds either physical string shape. Indexing it raw reads
             * the AetherString magic header as content, so every refcounted
             * error slot looks non-empty whatever it says: `parse_strict`
             * returns an empty one on SUCCESS and `or` took the handler.
             * aether_string_data yields the payload for either shape. */
            if (as_stmts) fprintf(gen->output, ";\n");
            else fprintf(gen->output, "; %s _ae_oer%d;\n", val_c, id);
            fprintf(gen->output, "if (_ae_g_oe%d._%d && aether_string_data((const void*)_ae_g_oe%d._%d)[0]) {\n",
                    id, err_idx, id, err_idx);
            /* The handler is a block (an expression is emitted above).
             * Block statements emit their own `#line` directives, which
             * must begin a line, hence the newlines bracketing them.
             *
             * The block's LAST statement is the handler's value: a bare
             * trailing expression (wrapped by the parser in an
             * AST_EXPRESSION_STATEMENT) is assigned to `_oer` so
             * `x = f() or { log(err) -1 }` yields -1 on the error path.
             * Before this, the trailing expression was emitted as a
             * discarded statement and `_oer` was read UNINITIALIZED: a
             * silent miscompile whenever the block didn't exit. A block
             * whose last statement leaves (return, panic, break, continue,
             * `exit(n)`, or an if or match every path of which leaves:
             * stmt_can_complete, the typechecker's own test, #3017) never
             * falls through, so no assignment is needed there; the
             * typechecker rejects every other ending, so by the time we
             * get here the last child is one or the other. */
            fprintf(gen->output, "const char* err = _ae_g_oe%d._%d; (void)err;\n",
                    id, err_idx);
            /* The handler's own scope: the slots it replaces are released at
             * its every exit, not only where it falls through. A handler
             * that leaves (`or { return "ERR" }`, a break, a continue) went
             * past the releases written after it, and leaked the error
             * message and, when boxed, the failed call's value. A return
             * takes a reference of its own to what it hands the caller (R3),
             * so `or { return err }` still hands over a live string.
             *   - the error slot `err`, dead once the handler is done, if
             *     statically heap;
             *   - the failed call's VALUE slot `_oe._0`, when the call or
             *     ask handed it over (`fresh`): the handler gives a value of
             *     its own, so the failed one is discarded and aliases
             *     nothing. A string whose ownership is unknown is left
             *     alone. */
            enter_scope(gen);
            /* What the block declares is the block's: another `or` beside it
             * declares the same name again. */
            int declared = gen->declared_var_count;
            if (owns && fresh)
                push_own_drop_carrier(gen, cg_internf("_ae_g_oe%d._0", id), vt, expr->line,
                                      expr->column);
            if (err_slot_heap) push_scoped_temp_free(gen, cg_internf("_ae_g_oe%d._%d", id, err_idx));
            int last = handler->child_count - 1;
            for (int j = 0; j < last; j++) {
                generate_statement(gen, handler->children[j]);
            }
            if (last >= 0 && handler->children[last] &&
                handler->children[last]->type == AST_EXPRESSION_STATEMENT &&
                handler->children[last]->child_count > 0 &&
                stmt_can_complete(gen->program, handler->children[last])) {
                ASTNode* hv = handler->children[last]->children[0];
                print_indent(gen);
                fprintf(gen->output, "_ae_oer%d = ", id);
                emit_result_value_take(gen, hv, vt);
                fprintf(gen->output, ";\n");
            } else if (last >= 0 && handler->children[last]) {
                generate_statement(gen, handler->children[last]);
            }
            fprintf(gen->output, "\n");
            exit_scope(gen);   /* the releases, where the handler falls through */
            truncate_declared_vars(gen, declared);
            /* Success path: yield the value slot as the result (must NOT be
             * freed — it is what the expression evaluates to); free only the
             * discarded success-sentinel error slot, again only when heap. */
            fprintf(gen->output, "} else { ");
            emit_result_slot_out(gen, vt, cg_internf("_ae_oer%d", id),
                                 cg_internf("_ae_g_oe%d._0", id), owns && !fresh);
            if (err_slot_heap)
                fprintf(gen->output, "; aether_heap_str_free((void*)_ae_g_oe%d._%d)", id, err_idx);
            fprintf(gen->output, "; }");
            if (as_stmts) {
                fprintf(gen->output, "\n");
                ctl_bind(expr, cg_internf("_ae_oer%d", id));
            } else {
                fprintf(gen->output, " _ae_oer%d; })", id);
            }
            break;
        }

        case AST_TUPLE_UNWRAP: {
            /* `expr!`, unwrap-or-trap. Evaluate the tuple once into a
             * temporary, panic if the trailing (string) error slot is
             * non-empty, and yield the first slot (#2765: a sequence of
             * temporaries, plain C):
             *
             *   (_u = <operand>,
             *    (_u._N && _u._N[0]) ? aether_panic(_u._N) : (void)0,
             *    _u._0)
             *
             * The error slot is non-empty iff its pointer is non-NULL AND
             * its first byte is not '\0' — matching the `err != ""`
             * convention every (value, err) wrapper uses (the "" success
             * sentinel is a non-NULL empty string). */
            if (expr->child_count == 0 || !expr->children[0]) break;
            ASTNode* operand = expr->children[0];
            /* #340: postfix `!` is polymorphic on the operand type. When the
             * operand is an optional `T?`, this is force-unwrap — yield the
             * wrapped value, panic on `none`, single-eval via a statement-
             * expression. The (value, err) tuple-unwrap form follows below. */
            Type* ot = operand->node_type;
            if (ot && ot->kind == TYPE_OPTIONAL) {
                static int fu_counter = 0;
                int id = fu_counter++;
                TempSeq s;
                seq_open(gen, &s);
                seq_let_named(gen, &s, get_c_type(ot), cg_internf("_ae_fu%d", id));
                generate_expression(gen, operand);
                seq_next(gen, &s);
                fprintf(gen->output, "_ae_fu%d.has ? (void)0 : aether_panic(\"forced_unwrap_none: forced unwrap of `none`\")",
                        id);
                seq_next(gen, &s);
                fprintf(gen->output, "_ae_fu%d.val", id);
                seq_close(gen, &s);
                break;
            }
            Type* tup = operand->node_type;
            if (!tup || tup->kind != TYPE_TUPLE || tup->tuple_count < 2) {
                /* Typechecker already rejected this; emit the operand
                 * bare so codegen doesn't crash on a malformed tree. */
                generate_expression(gen, operand);
                break;
            }
            /* #2765: done ahead of its statement (emit_control_prelude). */
            const char* done = ctl_lookup(expr);
            if (done) {
                fprintf(gen->output, "%s", done);
                break;
            }
            ensure_tuple_typedef(gen, tup);
            const char* tuple_c = get_c_type(tup);
            int err_idx = tup->tuple_count - 1;
            static int unwrap_tmp_counter = 0;
            int uid = unwrap_tmp_counter++;
            /* The error slot is read through aether_string_data, as the `or`
             * reads it: a heap one is a counted AetherString whose first
             * byte is its header's, so an empty one read raw looked like an
             * error and `x!` panicked on success. On success a heap slot is
             * the caller's `""` to free, as the `or` frees it. */
            int unw_err_heap = or_fallible_error_slot_is_heap(gen, operand);
            /* An array is given in its result struct, as a call's is
             * (array_value_in_struct), a place's with references of its own. */
            const char* arr_c = type_is_sized_array(tup->tuple_types[0])
                                ? c_result_type(tup->tuple_types[0]) : NULL;
            int unw_fresh = tuple_operand_handed_over(operand);
            int unw_retain = !unw_fresh && own_part_owns(gen, tup->tuple_types[0]);

            if (!(own_result_type(gen) && own_result_type(gen)->is_result)) {
                /* #2765: unwrap or panic, a sequence of temporaries. The
                 * propagating form below returns from the function, a
                 * statement, so it stays a statement expression. */
                TempSeq s;
                seq_open(gen, &s);
                seq_let_named(gen, &s, tuple_c, cg_internf("_ae_unw%d", uid));
                generate_expression(gen, operand);
                seq_next(gen, &s);
                /* A heap error string goes to the catcher with the panic
                 * (aether_panic_owned), as a heap-built message does. */
                fprintf(gen->output,
                        unw_err_heap
                            ? "(_ae_unw%d._%d && aether_string_data((const void*)_ae_unw%d._%d)[0]) ? aether_panic_owned(_ae_unw%d._%d, aether_unwind_free_str) : "
                            : "(_ae_unw%d._%d && aether_string_data((const void*)_ae_unw%d._%d)[0]) ? aether_panic(_ae_unw%d._%d) : ",
                        uid, err_idx, uid, err_idx, uid, err_idx);
                if (unw_err_heap)
                    fprintf(gen->output, "aether_heap_str_free((void*)_ae_unw%d._%d)", uid, err_idx);
                else
                    fprintf(gen->output, "(void)0");
                seq_next(gen, &s);
                if (arr_c) {
                    const char* w = seq_let(gen, &s, arr_c, "_ae_uwa");
                    fprintf(gen->output, "(%s){0}", arr_c);
                    seq_next(gen, &s);
                    emit_result_slot_out(gen, tup->tuple_types[0], w,
                                         cg_internf("_ae_unw%d._0", uid), unw_retain);
                    seq_next(gen, &s);
                    fprintf(gen->output, "%s", w);
                } else {
                    fprintf(gen->output, "_ae_unw%d._0", uid);
                }
                seq_close(gen, &s);
                break;
            }
            /* Propagating: as statements ahead of the statement
             * (emit_control_prelude), a statement expression where that
             * cannot be done (#2765, #2798). */
            int as_stmts = g_ctl_emitting == expr;
            if (as_stmts) {
                hoist_declare(gen, tuple_c, cg_internf("_ae_unw%d", uid));
                print_indent(gen);
                fprintf(gen->output, "_ae_unw%d = ", uid);
            } else {
                fprintf(gen->output, "({ %s _ae_unw%d = ", tuple_c, uid);
            }
            generate_expression(gen, operand);
            fprintf(gen->output, as_stmts ? ";\n" : "; ");
            /* #913: `expr!` on a (value, err) result. In a function whose
             * return type is itself a result (`T!`), PROPAGATE — return the
             * enclosing result with the error slot set (value slot zero-init),
             * V-style one-char propagation (a non-result function unwraps or
             * panics, above). The `return` inside the statement-expression
             * returns from the enclosing function, which is exactly the
             * propagation we want. */
            /* The propagation `return` is a genuine function exit, so it
             * must run the same cleanup every other `return` site runs.
             * Before this it ran NONE of it: a `T!` function that
             * propagated an error skipped its user `defer`s AND the
             * synthetic RAII carriers the compiler pushes (heap-string /
             * *StringSeq / struct-destroy exit frees), leaking everything
             * the function was holding, silently, on the error path only.
             *
             * The defers are emitted INSIDE the statement-expression's
             * `if`, immediately before the return, which needs no
             * restructuring of the expression: they are ordinary
             * statements. The trailing newline before them is load-bearing:
             * a defer body carries `#line` directives, and a `#` is only a
             * preprocessor directive at the START of a line. Emitted
             * mid-line (right after `if (...) {`) it is a stray `#` and the
             * C compiler rejects the file. */
            fprintf(gen->output,
                    "if (_ae_unw%d._%d && aether_string_data((const void*)_ae_unw%d._%d)[0]) {\n",
                    uid, err_idx, uid, err_idx);
            /* #1140: propagation is unambiguously an ERROR exit: we are
             * inside the `if` that tested the error slot. So `defer catch`
             * fires and `defer try` does not, and it is known statically,
             * with no runtime guard needed. */
            {
                DeferExit prev_exit = gen->defer_exit;
                gen->defer_exit = DEFER_EXIT_ERROR;
                emit_all_defers(gen);
                gen->defer_exit = prev_exit;
            }
            /* Issue #501: drain in-flight try frames, exactly as the
             * ordinary return path does: a propagation is just as
             * non-local an exit as a `return`. */
            emit_try_pops_for_nonlocal_exit(gen);
            /* The error slot handed on is the enclosing function's to give:
             * when its error position is heap (function_def_returns_heap_at
             * counts this propagation), it is wrapped as every other return
             * there is, a literal the operand returned copied. The operand's
             * value slot, discarded here, is given back when the operand
             * handed it over, as the `or` gives it back. */
            {
                Type* crt = own_result_type(gen);
                int cerr = crt->tuple_count - 1;
                int cur_err_heap =
                    cerr > 0 && crt->tuple_types && crt->tuple_types[cerr] &&
                    crt->tuple_types[cerr]->kind == TYPE_STRING && gen->current_function &&
                    !gen->in_main_function &&
                    (gen->current_function->type == AST_FUNCTION_DEFINITION ||
                     gen->current_function->type == AST_BUILDER_FUNCTION) &&
                    function_def_returns_heap_at(gen, gen->current_function, cerr);
                if (unw_fresh && own_part_owns(gen, tup->tuple_types[0]) &&
                    (tup->tuple_types[0]->kind != TYPE_STRING ||
                     or_fallible_value_slot_is_heap(gen, operand))) {
                    fprintf(gen->output, "\n%s;",
                            own_drop_expr(gen, tup->tuple_types[0], cg_internf("_ae_unw%d._0", uid)));
                }
                /* Leading newline for the same reason: a defer body can end
                 * mid-line, and the next thing must not be glued onto it. */
                if (cur_err_heap) {
                    fprintf(gen->output,
                            "\nreturn (%s){ ._1 = aether_uniform_heap_str((const char*)(_ae_unw%d._%d), %d) }; } ",
                            get_c_type(crt), uid, err_idx, unw_err_heap ? 1 : 0);
                } else {
                    fprintf(gen->output,
                            "\nreturn (%s){ ._1 = _ae_unw%d._%d }; } ",
                            get_c_type(crt), uid, err_idx);
                }
                if (unw_err_heap)
                    fprintf(gen->output, "aether_heap_str_free((void*)_ae_unw%d._%d); ", uid, err_idx);
            }
            const char* unw_value = cg_internf("_ae_unw%d._0", uid);
            if (arr_c) {
                const char* w = cg_internf("_ae_uwp%d", uid);
                if (as_stmts) hoist_declare(gen, arr_c, w);
                else fprintf(gen->output, "%s %s; ", arr_c, w);
                emit_result_slot_out(gen, tup->tuple_types[0], w, unw_value, unw_retain);
                fprintf(gen->output, "; ");
                unw_value = w;
            }
            if (as_stmts) {
                fprintf(gen->output, "\n");
                ctl_bind(expr, unw_value);
            } else {
                fprintf(gen->output, "%s; })", unw_value);
            }
            break;
        }

        case AST_NONE_LITERAL: {
            // #340: `none` — zero-init compound literal of the pinned optional
            // type (`{0}` sets has=0). Bare `{0}` only if unpinned (an error
            // path the typechecker already flagged).
            if (expr->node_type && expr->node_type->kind == TYPE_OPTIONAL &&
                expr->node_type->element_type &&
                expr->node_type->element_type->kind != TYPE_UNKNOWN) {
                fprintf(gen->output, "(%s){0}", get_c_type(expr->node_type));
            } else {
                fprintf(gen->output, "{0}");
            }
            break;
        }

        case AST_NULL_COALESCE: {
            // #340: `opt ?? default` -> opt.val if present, else default.
            if (expr->child_count < 2) break;
            ASTNode* operand = expr->children[0];
            Type* ot = operand->node_type;
            if (!ot || ot->kind != TYPE_OPTIONAL) { generate_expression(gen, operand); break; }
            static int nc_counter = 0;
            int id = nc_counter++;
            TempSeq s;
            seq_open(gen, &s);
            seq_let_named(gen, &s, get_c_type(ot), cg_internf("_ae_nc%d", id));
            generate_expression(gen, operand);
            seq_next(gen, &s);
            /* A slice `??` gives one of its own (slice_own.c's
             * rewrite_choice): a place's payload with a reference taken. */
            if (annotation_has_marker(expr->annotation, "slice_choice") &&
                !struct_value_handed_over(operand))
                fprintf(gen->output, "_ae_nc%d.has ? aether_slice_copy(_ae_nc%d.val) : (", id, id);
            else
                fprintf(gen->output, "_ae_nc%d.has ? _ae_nc%d.val : (", id, id);
            if (is_owned_string_unwrap(gen, expr)) {
                /* #2750: over an owned `string?` call the value is the
                 * call's string, a fresh one, so the default is made one of
                 * its own too (a fresh default adopted, anything else
                 * copied): the expression is uniformly a heap string its
                 * consumer frees, as a fallible's `or` is. */
                ASTNode* dflt = expr->children[1];
                fprintf(gen->output, "aether_uniform_heap_str((const char*)(");
                generate_expression(gen, dflt);
                fprintf(gen->output, "), %d)", is_fresh_heap_string_temp(gen, dflt) ? 1 : 0);
            } else if (is_owned_closure_unwrap(gen, expr)) {
                /* #3078: over an owned `fn?` call the value is the call's
                 * closure, a fresh one, so the default is taken as one of
                 * its own too (a fresh one adopted, any other retained):
                 * the expression is uniformly a closure its consumer gives
                 * back (closure_value_is_fresh). */
                emit_closure_take(gen, expr->children[1]);
            } else if (ot->element_type && ot->element_type->kind == TYPE_SUM &&
                       needs_sum_coerce(expr->children[1], ot->element_type)) {
                /* A variant default of a sum's optional is the sum's, as
                 * the value is: wrapped (#914), or the two arms of the
                 * conditional had no common type (#2839). */
                emit_sum_coerced(gen, expr->children[1], ot->element_type);
            } else {
                generate_expression(gen, expr->children[1]);
            }
            fprintf(gen->output, ")");
            seq_close(gen, &s);
            break;
        }

        case AST_OPTIONAL_CHAIN: {
            // #340: `opt?.field` -> fieldT? (none-propagating).
            if (expr->child_count == 0 || !expr->value) break;
            ASTNode* operand = expr->children[0];
            Type* ot = operand->node_type;   // optional<struct> | optional<*struct>
            Type* rt = expr->node_type;      // fieldT?
            if (!ot || ot->kind != TYPE_OPTIONAL || !rt || rt->kind != TYPE_OPTIONAL) {
                generate_expression(gen, operand); break;
            }
            Type* inner = ot->element_type;
            const char* acc = (inner && inner->kind == TYPE_PTR) ? "->" : ".";
            const char* rc = get_c_type(rt);   /* interned, kept across the calls below */
            static int oc_counter = 0;
            int id = oc_counter++;
            TempSeq s;
            seq_open(gen, &s);
            seq_let_named(gen, &s, get_c_type(ot), cg_internf("_ae_g_oc%d", id));
            generate_expression(gen, operand);
            seq_next(gen, &s);
            const char* held = cg_internf("_ae_g_oc%d.val", id);
            if (acc[0] == '-') held = c_ptr_checked(gen, held, expr->value, expr);
            fprintf(gen->output, "_ae_g_oc%d.has ? (%s){ .has = 1, .val = %s%s%s } : (%s){0}",
                    id, rc, held, acc, expr->value, rc);
            seq_close(gen, &s);
            break;
        }

        case AST_IF_EXPRESSION:
            // if cond { then } else { else } → C ternary: ((cond) ? (then) : (else))
            /* #2824: parenthesised whole. The source's parentheses are not
             * a node, and `?:` binds looser than any operator around it:
             * `y + (if c { 10 } else { 20 })` was `(y + c) ? 10 : 20`. */
            if (expr->child_count >= 3) {
                /* #2983: a branch whose type the expression's takes (a
                 * variant beside its sum, a T beside a T?) is coerced into
                 * it, as a binding of the branch would be: `?:` takes two
                 * operands of one type. */
                Type* vt = expr->node_type;
                if (vt && vt->kind == TYPE_OPTIONAL && needs_optional_coerce(expr, vt)) {
                    emit_optional_coerced(gen, expr, vt);
                    break;
                }
                int sum = vt && vt->kind == TYPE_SUM;
                fprintf(gen->output, "((");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, ") ? (");
                for (int k = 1; k <= 2; k++) {
                    ASTNode* br = expr->children[k];
                    if (k == 2) fprintf(gen->output, ") : (");
                    if (sum && needs_sum_coerce(br, vt)) {
                        emit_sum_coerced(gen, br, vt);
                    } else if (signed_join_of_unsigned(vt, br->node_type)) {
                        /* #3064: an unsigned branch of a signed join (`-1`
                         * beside a uint32 is a long) is converted first:
                         * C's `?:` makes an int beside an unsigned int
                         * unsigned, and -1 was 4294967295. */
                        fprintf(gen->output, "(%s)(", get_c_type(vt));
                        generate_expression(gen, br);
                        fprintf(gen->output, ")");
                    } else {
                        generate_expression(gen, br);
                    }
                }
                fprintf(gen->output, "))");
            }
            break;

        case AST_SIZEOF:
            // sizeof(TypeName) → C sizeof(struct TypeName). Extern/struct
            // types emit as `struct <Name>` (same convention as
            // `as *StructName`), so the value always tracks the real C
            // layout. #3174: any other type is the C type it lowers to,
            // an array its element type and length.
            if (expr->child_count > 0 && expr->children[0] &&
                expr->children[0]->type == AST_TYPE_ANNOTATION && expr->children[0]->node_type &&
                !(expr->value && expr->children[0]->node_type->kind == TYPE_STRUCT)) {
                Type* t = expr->children[0]->node_type;
                if (type_is_sized_array(t) && t->element_type) {
                    fprintf(gen->output, "((int)sizeof(%s[%d]))", get_c_type(t->element_type),
                            t->array_size);
                } else {
                    fprintf(gen->output, "((int)sizeof(%s))", get_c_type(t));
                }
            } else {
                fprintf(gen->output, "((int)sizeof(%s %s))", aether_c_tag(expr->value), expr->value);
            }
            break;

        case AST_SCHEMA_OF:
            // #2298: the body of a synthesized `T_schema()`: the address of
            // T's static field table (codegen_schema.c emits the getter).
            fprintf(gen->output, "((void*)_ae_schema_%s())", expr->value);
            break;

        case AST_OFFSETOF:
            // offsetof(TypeName, field) → C offsetof(struct TypeName, field).
            // #3174: a qualified struct (`gpu.Shader`) rides in a type
            // child, the field after it.
            if (expr->child_count >= 2 && expr->children[0]->type == AST_TYPE_ANNOTATION &&
                expr->children[0]->node_type && expr->children[1]->value) {
                fprintf(gen->output, "((int)offsetof(%s, %s))",
                        get_c_type(expr->children[0]->node_type), expr->children[1]->value);
            } else if (expr->child_count >= 1 && expr->children[0]->value) {
                fprintf(gen->output, "((int)offsetof(%s %s, %s))", aether_c_tag(expr->value),
                        expr->value, expr->children[0]->value);
            } else {
                fprintf(gen->output, "/* malformed offsetof */0");
            }
            break;

        case AST_BITSET_LITERAL:
            // #1046 `bit_set[E]{ E.A, E.B }` → `((1ULL<<E_A) | (1ULL<<E_B))`.
            // Each member is the enum constant (= its bit position); the empty
            // set is `0ULL`. Fully constant-foldable by the C compiler.
            if (expr->child_count == 0) {
                fprintf(gen->output, "0ULL");
            } else {
                fprintf(gen->output, "(");
                for (int i = 0; i < expr->child_count; i++) {
                    if (i > 0) fprintf(gen->output, " | ");
                    fprintf(gen->output, "(1ULL << (");
                    generate_expression(gen, expr->children[i]);
                    fprintf(gen->output, "))");
                }
                fprintf(gen->output, ")");
            }
            break;

        case AST_BITSET_CARD:
            // #1046 `card(s)` → popcount of the backing word.
            if (expr->child_count >= 1) {
                fprintf(gen->output, "((int)_AE_POPCOUNT64((unsigned long long)(");  /* #2799 */
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, ")))");
            } else {
                fprintf(gen->output, "/* malformed card */0");
            }
            break;

        case AST_VA_START:
            // The variadic function's prologue declared `va_list __ae_va`
            // and called va_start. This expression just yields its
            // address as the opaque cookie ptr the va_arg/va_end
            // intrinsics consume.
            fprintf(gen->output, "((void*)&__ae_va)");
            break;

        case AST_VA_ARG:
            // va_arg(vap, T) → va_arg(*(va_list*)(vap), <ctype>).
            if (expr->child_count >= 1) {
                fprintf(gen->output, "va_arg(*(va_list*)(");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "), %s)",
                        expr->node_type ? get_c_type(expr->node_type) : "void*");
            } else {
                fprintf(gen->output, "/* malformed va_arg */0");
            }
            break;

        case AST_VA_END:
            // va_end(vap) → va_end(*(va_list*)(vap)).
            if (expr->child_count >= 1) {
                fprintf(gen->output, "va_end(*(va_list*)(");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
            } else {
                fprintf(gen->output, "/* malformed va_end */");
            }
            break;

        case AST_IDENTIFIER:
            if (!expr->value) { fprintf(gen->output, "/* NULL identifier */0"); break; }
            if (!gen->generating_lvalue && reads_float_held(gen, expr)) {
                fprintf(gen->output, "((%s)", get_c_type(expr->node_type));
                gen->generating_lvalue = 1;   /* the variable itself */
                generate_expression(gen, expr);
                gen->generating_lvalue = 0;
                fprintf(gen->output, ")");
                break;
            }
            /* #2799: in a file-scope constant's initializer, a constant it
             * names is written as that constant's own initializer. C's
             * `static const` initializer must be a constant expression, and
             * another `static const` object is not one: GCC folded it, ISO C
             * and cl.exe (C2099) do not. The initializer goes in as a value
             * of the constant's own C type, as the object would have read:
             * `const F: float = 1` is `((double)(1))`, so `F / 2` is 0.5,
             * and a `long` constant shifts as a long (#2799 review). */
            if (gen->in_const_init && gen->in_const_init < 64) {
                ASTNode* cd = file_scope_value_const(gen->program, expr->value);
                if (cd) {
                    Type* ct = cd->node_type;
                    int typed = ct && ct->kind != TYPE_UNKNOWN && ct->kind != TYPE_VOID;
                    gen->in_const_init++;
                    if (typed) fprintf(gen->output, "((%s)(", get_c_type(ct));
                    else fprintf(gen->output, "(");
                    generate_expression(gen, cd->children[0]);
                    fprintf(gen->output, typed ? "))" : ")");
                    gen->in_const_init--;
                    break;
                }
            }
            /* #error-unification P3: a fault member is its qualified name
             * (`"<ns>.<name>"`), so it prints and compares through the value
             * itself, across `.so`s too. Under R1 that is the name's pinned
             * string: one object per distinct name, which keeps a pointer
             * fast path for two uses of one fault. A local of the same name
             * is the local. */
            if (strmap_has(&gen->fault_members, expr->value) && !is_var_declared(gen, expr->value)) {
                emit_string_literal_node(gen, strmap_get(&gen->fault_members, expr->value));
                break;
            }
            // #1068 flow-narrowed optional: inside `if x != none { ... }` the
            // typechecker marked this read of `x` as narrowed, so emit the inner
            // value `x.val` of the `ae_opt` struct. Presence is proven by the
            // guard, so there is NO runtime none-check (zero cost).
            if (expr->annotation && strcmp(expr->annotation, "__opt_narrowed") == 0) {
                /* An actor's state field is read from its struct. */
                fprintf(gen->output, "%s.val", capture_source(gen, expr->value));
                break;
            }
            // Source-location intrinsics (#265) — `__LINE__` / `__FILE__` /
            // `__func__` substitute literal AST-node line, source-file path,
            // and the enclosing function's name. No call syntax: they're spelled as
            // identifiers but produce literal values at codegen.
            //
            // Caller-site capture (Phase A2.2): when used as a default
            // function argument — `f(msg, line: int = __LINE__)` —
            // `f(msg)` substitutes the call site's line, not the
            // function definition's. The typechecker's default-fill
            // path clones the default expression at the call site and
            // calls rewrite_caller_site_intrinsics() on the clone to
            // overwrite `expr->line` with the call's line BEFORE
            // codegen sees it. So this codegen path always emits the
            // right number whether the intrinsic is at an explicit
            // call site or substituted from a default.
            /* A `#line` directive's file and line (docs/line-directive.md),
             * looked up by the file the node is in. */
            const char* at_file = expr->source_file ? expr->source_file : gen->source_file;
            if (strcmp(expr->value, "__LINE__") == 0) {
                int line = expr->line;
                aether_linemap_lookup(at_file, expr->line, NULL, &line);
                fprintf(gen->output, "%d", line);
                break;
            }
            if (strcmp(expr->value, "__FILE__") == 0) {
                /* Use C string literal escaping for safety against `\` and `"`
                 * in path components (Windows paths in particular). */
                const char* file = gen->source_file;
                aether_linemap_lookup(at_file, expr->line, &file, NULL);
                const char* path = file ? codegen_output_path(file) : "(unknown)";
                fputc('"', gen->output);
                for (const char* p = path; *p; p++) {
                    if (*p == '\\' || *p == '"') fputc('\\', gen->output);
                    fputc(*p, gen->output);
                }
                fputc('"', gen->output);
                break;
            }
            if (strcmp(expr->value, "__func__") == 0) {
                /* The enclosing function's own name, the one a contract's
                 * message gives it (emit_contract_check). C99's `__func__`
                 * names the C function the body is emitted as, which is
                 * codegen's choice and not always the function's name: an
                 * @inline function's body (`<name>__aether_inline`, #3849),
                 * a slice view (#3029), a clause of a set, a @c_callback's
                 * bound symbol, main under --emit=lib. A closure or
                 * arrow-function body has no name of its own and keeps C's,
                 * its generated wrapper's. */
                ASTNode* fn = gen->current_function;
                if (fn && fn->value && (fn->type == AST_FUNCTION_DEFINITION ||
                                        fn->type == AST_BUILDER_FUNCTION ||
                                        fn->type == AST_MAIN_FUNCTION)) {
                    fprintf(gen->output, "\"%s\"", ast_written_name(fn));
                } else {
                    fprintf(gen->output, "__func__");
                }
                break;
            }
            // Route 1: promoted captures are `int* name` — dereference on read.
            // Applies uniformly in outer function bodies and in closure bodies;
            // the difference is only at declaration time (outer: malloc+init;
            // closure: alias from _ae_env->name).
            // Exception: nodes annotated "raw_promoted" are passing the raw
            // pointer (e.g. to free()) and must not be dereferenced.
            if (is_promoted_capture(gen, expr->value) &&
                !(expr->annotation && strcmp(expr->annotation, "raw_promoted") == 0)) {
                fprintf(gen->output, "(*%s)", expr->value);
                break;
            }
            // Env-backed captures (mutated inside a closure body) have no local
            // alias — reads and writes must go through _ae_env->name.
            // NOTE: with Route 1, mutated captures are promoted instead, so
            // this path is only taken when current_env_captures is populated
            // with a name that is NOT also promoted (legacy fallback).
            {
                int is_env_cap = 0;
                for (int i = 0; i < gen->current_env_capture_count; i++) {
                    if (gen->current_env_captures[i] &&
                        strcmp(gen->current_env_captures[i], expr->value) == 0) {
                        is_env_cap = 1;
                        break;
                    }
                }
                if (is_env_cap) {
                    fprintf(gen->output, "_ae_env->%s", expr->value);
                    break;
                }
            }
            /* #2055: a function named as a value -- the typechecker marked
             * it -- is an _AeClosure over the bare-fn adapter, the same
             * lowering a bare function gets as a `fn` argument. */
            if (expr->annotation && strcmp(expr->annotation, "fn_value") == 0 &&
                find_function_definition_by_name(gen->program, expr->value)) {
                register_bare_fn_adapter(gen, expr->value);
                fprintf(gen->output,
                        "(_AeClosure){ .fn = (void(*)(void))_aether_bare_adapter_%s, .env = NULL }",
                        expr->value);
                break;
            }
            // Identifier-as-value naming a @c_callback function: emit
            // the C symbol the annotation binds to (#235), so passing
            // an Aether function as a function pointer to a C extern
            // resolves at link time. Handles both in-file callbacks
            // (Aether-side name == AST value) and imported-module ones
            // (AST value is the post-merge prefixed form).
            {
                const char* cb_sym = lookup_c_callback_symbol(gen, expr->value);
                if (cb_sym) {
                    /* Cast as the fn_addr emit below casts (#3951). */
                    if (expr->annotation && strcmp(expr->annotation, "fn_addr") == 0 &&
                        is_fnptr_type(expr->node_type))
                        fprintf(gen->output, "((%s)%s)",
                                fnptr_c_spelling(expr->node_type, NULL), cb_sym);
                    else
                        fprintf(gen->output, "%s", cb_sym);
                    break;
                }
            }
            /* A function's address under `as fn(...)`: the definition's C
             * spelling, which safe_c_name mangles away from libc symbols.
             * After the @c_callback lookup, whose bound symbol is the
             * definition's spelling for those functions. */
            if (expr->annotation && strcmp(expr->annotation, "fn_addr") == 0 &&
                find_function_definition_by_name(gen->program, expr->value)) {
                /* Typed as the C function pointer of the slot it goes
                 * into, it is cast to that type: a function over `*T`
                 * goes where the slot passes `ptr` (fn_param_takes), and
                 * C names the two pointers apart. */
                if (is_fnptr_type(expr->node_type))
                    fprintf(gen->output, "((%s)%s)", fnptr_c_spelling(expr->node_type, NULL),
                            safe_c_name(expr->value));
                else
                    fprintf(gen->output, "%s", safe_c_name(expr->value));
                break;
            }
            if (!gen->generating_lvalue && module_string_var_read(gen, expr)) {
                emit_module_string_read(gen, expr->value);
                break;
            }
            if (!gen->generating_lvalue && module_slice_var_read(gen, expr)) {   /* #3568 */
                emit_module_slice_read(gen, expr->value);
                break;
            }
            if (gen->current_actor) {
                int is_state_var = 0;
                for (int i = 0; i < gen->state_var_count; i++) {
                    if (strcmp(expr->value, gen->actor_state_vars[i]) == 0) {
                        is_state_var = 1;
                        break;
                    }
                }
                if (is_state_var) {
                    // `state_self_alias` lets the spawn-time timeout
                    // expression resolve state fields against the
                    // local `actor` (the only handle in scope at the
                    // alloc site). Everywhere else the alias is NULL
                    // and we emit the canonical `self->field`.
                    const char* alias = gen->state_self_alias
                                      ? gen->state_self_alias
                                      : "self";
                    /* #3772: an atomic field is read relaxed. A store
                     * target is never this read: the assignment, `op=`
                     * and `++` emitters write the field themselves. */
                    if (!gen->generating_lvalue && actor_state_atomic_bits(gen, expr->value))
                        fprintf(gen->output, "AETHER_STATE_LOAD(%s->%s)", alias, expr->value);
                    else
                        fprintf(gen->output, "%s->%s", alias, expr->value);
                } else {
                    fprintf(gen->output, "%s", expr->value);
                }
            } else {
                fprintf(gen->output, "%s", expr->value);
            }
            break;
        
        case AST_MEMBER_ACCESS:
            if (expr->child_count > 0) {
                ASTNode* child = expr->children[0];
                /* #1286: `s.len` — a slice's element count, an array's size. */
                if (expr->value && strcmp(expr->value, "len") == 0 &&
                    child->node_type && child->node_type->kind == TYPE_ARRAY) {
                    if (type_is_slice(child->node_type)) {
                        /* #3843: a `for x in xs` loop's own length counts in
                         * 64 bits (the parser marks it `len64`); a user's
                         * `.len` is an int, checked, not wrapped. */
                        int wide = annotation_has_marker(expr->annotation, "len64");
                        fprintf(gen->output, wide ? "(aether_slice_len(" : "(aether_slice_len_int(");
                        generate_expression(gen, child);
                        fprintf(gen->output, "))");
                    } else {
                        fprintf(gen->output, "(%d)", child->node_type->array_size);
                    }
                    break;
                }
                /* #2146: a lane read — `v.x` is the C vector's `v[0]`. */
                if (child->node_type && expr->value) {
                    int lane = lane_accessor_index(child->node_type->kind, expr->value);
                    if (lane >= 0 && (child->node_type->kind == TYPE_F32X8 ||
                                      child->node_type->kind == TYPE_I32X8)) {
                        /* #2428: the halves form is a struct. The macro is
                         * `v[i]` natively and `v.lo[i]` in halves (.x-.w are
                         * lanes 0-3), an lvalue either way, so a lane write
                         * works as a read does. */
                        fprintf(gen->output, "_AE_LANE8_LOW(");
                        generate_expression(gen, child);
                        fprintf(gen->output, ", %d)", lane);
                        break;
                    }
                    if (lane >= 0 && (child->node_type->kind == TYPE_F64X4 ||
                                      child->node_type->kind == TYPE_I64X4)) {
                        /* #4081: `v[i]` natively; in halves lanes 0-1 are
                         * `.lo` and 2-3 `.hi`, an lvalue either way. */
                        fprintf(gen->output, "_AE_LANE4D(");
                        generate_expression(gen, child);
                        fprintf(gen->output, ", %d)", lane);
                        break;
                    }
                    if (lane >= 0) {
                        fprintf(gen->output, "(");
                        generate_expression(gen, child);
                        fprintf(gen->output, ")[%d]", lane);
                        break;
                    }
                }
                /* #891 @c_struct overlay read (handles nested chains
                 * `s.a.b.c`): flatten to the overlay-pointer root + dotted
                 * field path, then emit aether_mem_get_<width> at the
                 * cumulative offset. Width is DERIVED from the field type. */
                if (expr->value) {
                    const char* cpath = NULL;
                    ASTNode* root = aether_c_struct_chain(expr, &cpath);
                    if (root) {
                        long off = 0; const char* width = NULL;
                        const char* sname = root->node_type->element_type->struct_name;
                        if (aether_c_struct_resolve(sname, cpath, &off, &width) && width) {
                            fprintf(gen->output, "aether_mem_get_%s((void*)(", width);
                            emit_ptr_checked(gen, root, cpath, expr);
                            fprintf(gen->output, "), %ld)", off);
                        } else {
                            fprintf(gen->output, "/* @c_struct: unknown field %s.%s */0",
                                    sname, cpath);
                        }
                        break;
                    }
                }
                /* #1132 bitstruct field read: `b.f` -> `((b >> lo) & mask)`.
                 *
                 * The mask is applied AFTER the shift and the backing word is
                 * unsigned, so the result can never be sign-extended — which is
                 * exactly the bug a C bitfield has (gcc gives `int x : 3` a
                 * SIGNED representation, so a stored 0b111 reads back as -1).
                 * A bool field compares against 0 so the result is a clean 0/1. */
                if (expr->value) {
                    const char* bname = aether_bitstruct_base_name(expr);
                    if (bname) {
                        int lo = 0, hi = 0, is_bool = 0;
                        const char* backing = NULL;
                        if (aether_bitstruct_resolve(bname, expr->value, &lo, &hi,
                                                     &is_bool, &backing)) {
                            unsigned long long mask = aether_bitstruct_mask(lo, hi);
                            /* Fully parenthesised: this can be embedded in any
                             * larger expression without precedence surprises. */
                            fprintf(gen->output, "(((");
                            generate_expression(gen, child);
                            if (lo > 0) fprintf(gen->output, " >> %d", lo);
                            fprintf(gen->output, ") & 0x%llxULL)%s)", mask,
                                    is_bool ? " != 0" : "");
                            break;
                        }
                        fprintf(gen->output, "/* bitstruct: unknown field %s.%s */0",
                                bname, expr->value);
                        break;
                    }
                }
                if (child->node_type && child->node_type->kind == TYPE_DURATION && expr->value) {
                    long long scale = duration_accessor_scale(expr->value);
                    if (scale == 1) {
                        generate_expression(gen, child);
                    } else if (scale > 1) {
                        fprintf(gen->output, "((double)(");
                        generate_expression(gen, child);
                        fprintf(gen->output, ") / %.1f)", (double)scale);
                    } else {
                        fprintf(gen->output, "0");
                    }
                    break;
                }

                int needs_atomic = 0;
                if (child->node_type && child->node_type->kind == TYPE_ACTOR_REF && expr->value &&
                    !gen->current_actor && !gen->generating_lvalue) {
                    /* #2466: an atomic_load only for a field the actor struct
                     * declares atomic, decided by its type, not its name. */
                    const Type* at = child->node_type->element_type;
                    needs_atomic = at && at->kind == TYPE_STRUCT &&
                        actor_state_field_is_atomic(gen, at->struct_name, expr->value);
                }

                if (needs_atomic) {
                    fprintf(gen->output, "atomic_load(&");
                    generate_expression(gen, child);
                    fprintf(gen->output, "->%s)", expr->value);
                } else if (child->node_type && child->node_type->kind == TYPE_ACTOR_REF) {
                    generate_expression(gen, child);
                    fprintf(gen->output, "->%s", expr->value);
                } else if (child->node_type && child->node_type->kind == TYPE_PTR &&
                           child->node_type->element_type &&
                           child->node_type->element_type->kind == TYPE_STRUCT) {
                    /* Pointer-to-struct (`*StructName`) — emit `->field`.
                     * Produced by `expr as *StructName`, by `*T` type
                     * annotations on locals/params, and by struct fields
                     * of pointer-to-struct type. */
                    emit_ptr_checked(gen, child, expr->value, expr);
                    fprintf(gen->output, "->%s", expr->value);
                } else if (child->type == AST_IDENTIFIER && child->value &&
                           (!child->node_type ||
                            child->node_type->kind == TYPE_UNKNOWN) &&
                           name_is_ptr_struct_cast_local(gen, child->value)) {
                    /* #datastar-10: an `as *Struct` local whose type did not
                     * survive into this context (a struct-literal initialiser
                     * is the case that bit). It is still a pointer. */
                    if (gen->null_check) {
                        fprintf(gen->output, "AETHER_NN(");
                        generate_expression(gen, child);
                        fprintf(gen->output, ", %s)", null_check_text(expr->value, expr));
                    } else {
                        generate_expression(gen, child);
                    }
                    fprintf(gen->output, "->%s", expr->value);
                } else {
                    generate_expression(gen, child);
                    fprintf(gen->output, ".%s", expr->value);
                }
            }
            break;

        case AST_PTR_AS_STRUCT_CAST:
            /* `expr as *StructName` — emit `((StructName*)(expr))`.
             * The result is consumed by member-access codegen above,
             * which dispatches on TYPE_PTR{element=TYPE_STRUCT} and
             * emits `->field`.
             *
             * For `@c_import` structs (no aetherc-emitted typedef),
             * use `struct StructName*` instead — bare `StructName*`
             * fails for headers that don't ship `typedef struct N N;`. */
            if (expr->child_count > 0 && expr->value) {
                if (aether_is_c_struct_overlay(expr->value)) {
                    /* #891: a @c_struct overlay has NO C struct type — it's a
                     * pure-offset lens. The cast is just the raw pointer;
                     * member access lowers to mem_get_* / set_* at offsets. */
                    fprintf(gen->output, "((void*)(");
                } else if (aether_is_c_import_struct(expr->value)) {
                    fprintf(gen->output, "((%s %s*)(", aether_c_tag(expr->value), expr->value);
                } else {
                    fprintf(gen->output, "((%s*)(", expr->value);
                }
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
            }
            break;

        case AST_SLICE_EXPR: {
            /* #1286 `s[lo..hi]` — a checked sub-slice sharing the backing
             * store; `[..]` alone is the whole thing as a slice. */
            if (expr->child_count < 1 || !expr->value) break;
            ASTNode* base = expr->children[0];
            const char* shape = expr->value;
            const char* elem = slice_elem_c_type(expr->node_type);
            ASTNode* lo = NULL; ASTNode* hi = NULL;
            if (strcmp(shape, "lo..hi") == 0) { lo = expr->children[1]; hi = expr->children[2]; }
            else if (strcmp(shape, "lo..") == 0) { lo = expr->children[1]; }
            else if (strcmp(shape, "..hi") == 0) { hi = expr->children[1]; }
            if (!lo && !hi) {
                /* Slice ownership: `xs[..]` of a slice is a view of it,
                 * never the owner itself, so nothing frees through it. */
                int lend = type_is_slice(base->node_type);
                if (lend) fprintf(gen->output, "aether_slice_lend(");
                generate_expression_as_slice(gen, base);
                if (lend) fprintf(gen->output, ")");
                break;
            }
            if (codegen_slice_range_proven(gen, expr)) {
                /* A view of a raw pointer whose 0 <= lo <= hi is proven. */
                if (gen->bounds_report) record_bounds(gen, expr, "slice range", BOUNDS_ELIDED);
                fprintf(gen->output, "aether_slice_view_sub(");
                generate_expression_as_slice(gen, base);
                fprintf(gen->output, ", (int64_t)(");
                if (lo) generate_expression(gen, lo); else fprintf(gen->output, "0");
                fprintf(gen->output, "), ");
                if (hi) {
                    fprintf(gen->output, "(uint64_t)(int64_t)(");
                    generate_expression(gen, hi);
                    fprintf(gen->output, ")");
                } else {
                    fprintf(gen->output, "AETHER_SLICE_UNBOUNDED");
                }
                fprintf(gen->output, ", sizeof(%s))", elem);
                break;
            }
            if (hi && codegen_subslice_proven(gen, expr)) {
                /* A sub-slice of a slice whose 0 <= lo <= hi <= len is
                 * proven: a view of its elements, owning nothing. */
                if (gen->bounds_report) record_bounds(gen, expr, "slice range", BOUNDS_ELIDED);
                fprintf(gen->output, "aether_slice_sub_proven(");
                generate_expression_as_slice(gen, base);
                fprintf(gen->output, ", (int64_t)(");
                if (lo) generate_expression(gen, lo); else fprintf(gen->output, "0");
                fprintf(gen->output, "), (int64_t)(");
                generate_expression(gen, hi);
                fprintf(gen->output, "), sizeof(%s))", elem);
                break;
            }
            if (gen->bounds_report)
                record_bounds(gen, expr, "slice range",
                              base->type == AST_PTR_AS_ARRAY_CAST || expr_is_c_view_of_slice(gen, base)
                              ? BOUNDS_RAW_RANGE : BOUNDS_KEPT);
            fprintf(gen->output, hi ? "aether_slice_sub(" : "aether_slice_from(");
            generate_expression_as_slice(gen, base);
            fprintf(gen->output, ", (int64_t)(");
            if (lo) generate_expression(gen, lo); else fprintf(gen->output, "0");
            fprintf(gen->output, ")");
            if (hi) {
                fprintf(gen->output, ", (int64_t)(");
                generate_expression(gen, hi);
                fprintf(gen->output, ")");
            }
            fprintf(gen->output, ", sizeof(%s), ", elem);
            emit_slice_diag_file(gen, expr);
            fprintf(gen->output, ", %d)", expr->line);
            break;
        }

        case AST_SLICE_FROM_ARRAY:
            /* #1286: a `T[N]` array (or `null`, length 0) into a `T[]` slot.
             * An array LITERAL gets storage that lives as long as the
             * enclosing block (emit_frame_literal), as the `T[N]` it is. The
             * empty literal `[]` has no elements to hold: like `null`, it is
             * the empty slice over no storage (#2767). */
            if (expr->child_count > 0) {
                ASTNode* src = expr->children[0];
                if (is_empty_slice_value(expr)) {
                    fprintf(gen->output, "aether_slice_make((void*)0, 0)");
                    break;
                }
                if (emit_counted_literal(gen, expr, src,
                                         expr->node_type ? expr->node_type->element_type : NULL))
                    break;
                /* #3072: a view of an array's elements owns nothing:
                 * `free` of it panics (aether_slice_free). */
                fprintf(gen->output, "%s(void*)(", slice_over_storage(gen, src));
                if (src->type == AST_ARRAY_LITERAL && src->child_count > 0)
                    emit_frame_literal(gen, src, slice_elem_c_type(expr->node_type),
                                       src->child_count);
                else
                    generate_expression(gen, src);
                fprintf(gen->output, "), %s))", expr->value ? expr->value : "0");
            }
            break;

        case AST_SLICE_TO_PTR:
            /* #1286: a slice into a raw-pointer slot — its element pointer. */
            if (expr->child_count > 0) generate_expression_as_elem_ptr(gen, expr->children[0]);
            break;

        case AST_PTR_AS_ARRAY_CAST:
            /* `expr as T[]` — an unbounded slice VIEW over a raw pointer
             * (#1286): `aether_slice_view((void*)(expr))`. Indexing it is
             * unchecked, as it always was for this cast; `.len` is -1;
             * sub-slicing with an explicit end bounds it. No allocation.
             * Same systems-programming escape hatch as `as *StructName`,
             * just at a buffer-element granularity. */
            if (expr->child_count > 0 && expr->node_type &&
                expr->node_type->kind == TYPE_ARRAY &&
                expr->node_type->element_type) {
                fprintf(gen->output, "aether_slice_view((void*)(");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
            }
            break;

        case AST_VALUE_CAST:
            /* `expr as T` (#480) — zero-cost nominal (un)wrap or numeric
             * conversion. Emit a plain C cast to the target's machine type;
             * for a distinct target, node_type->kind is the base kind, so
             * get_c_type yields the base C type (no runtime cost). */
            if (expr->child_count > 0 && expr->node_type &&
                expr->node_type->kind == TYPE_OPTIONAL) {
                /* `none as T?` is the absent value of the type written, and
                 * `o as T?` on a `T?` is `o`. C has no cast to a struct. */
                if (expr->children[0]->type == AST_NONE_LITERAL)
                    fprintf(gen->output, "((%s){0})", get_c_type(expr->node_type));
                else
                    generate_expression(gen, expr->children[0]);
            } else if (expr->child_count > 0 && expr->node_type &&
                emit_float_to_int(gen, expr->children[0], expr->node_type)) {
                /* #3524: a float into an integer type saturates. */
            } else if (expr->child_count > 0 && expr->node_type) {
                fprintf(gen->output, "((%s)(", get_c_type(expr->node_type));
                /* #2304: `s as ptr` on a slice is its element pointer, as a
                 * slice passed to a `ptr` slot is; a C cast of the
                 * AetherSlice struct itself does not compile. */
                if (expr->node_type->kind == TYPE_PTR)
                    generate_expression_as_elem_ptr(gen, expr->children[0]);
                else
                    generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
            } else if (expr->child_count > 0) {
                generate_expression(gen, expr->children[0]);
            }
            break;

        case AST_PTR_AS_FN_CAST:
            /* `expr as fn(T1, T2, ...) -> R` — at this node we emit
             * just `((void*)(expr))`.  The signature is carried on
             * expr->node_type (TYPE_FUNCTION with is_fnptr=1) and is
             * consulted at the CALL site (AST_FUNCTION_CALL) to emit
             * the typed C function-pointer cast around the invocation.
             * This split keeps storage of fn-pointer locals uniform
             * (`void*`) regardless of signature, so locals/params can
             * be reassigned across compatible signatures without
             * C-side typedef churn. */
            if (expr->child_count > 0) {
                fprintf(gen->output, "((void*)(");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
            }
            break;
            
        case AST_BINARY_EXPRESSION:
            /* #3568: a store into a slice element or an element's slice
             * field (slice ownership's `place = __slice_set(place, v)`,
             * marked `slice_store`) is the intrinsic's whole: it takes the
             * place, makes the value and stores it, in the order that holds
             * (emit_slice_own_intrinsic). C's `=` evaluates its two sides
             * in the order it likes, and the place taken before the value
             * was stale once the value's making moved the buffer. */
            if (expr->value && strcmp(expr->value, "=") == 0 && expr->child_count == 2 &&
                expr->children[1] && expr->children[1]->type == AST_FUNCTION_CALL &&
                annotation_has_marker(expr->children[1]->annotation, "slice_store") &&
                hoist_ready(gen)) {
                generate_expression(gen, expr->children[1]);
                break;
            }
            /* #3549: a comparison borrows its operands (R3), as a call its
             * arguments, by the same rule (arg_drain_select): a fresh string
             * operand is held in a temporary while the comparison reads it
             * and released after, whichever comparison it is (by bytes,
             * against `null`, an optional against a value). The comparison
             * is then generated inside, reading the temporaries. */
            if (expr != g_operand_temps_wrapping && is_comparison(expr)) {
                ArgDrainWrap ow;
                memset(&ow, 0, sizeof(ow));
                ow.have_value = 1;
                ow.ret_ct = "int";
                arg_drain_select(gen, expr, 0, NULL, NULL, 0, &ow, ARG_SEL_OPERATOR);
                if (ow.count > 0) {
                    const ASTNode* saved_cmp = g_operand_temps_wrapping;
                    g_operand_temps_wrapping = expr;
                    gen->in_condition = 0;
                    arg_drain_open(gen, expr, &ow);
                    generate_expression(gen, expr);
                    arg_drain_close(gen, expr, &ow);
                    g_operand_temps_wrapping = saved_cmp;
                    break;
                }
            }
            if (expr->child_count >= 2 &&
                ((expr->node_type && expr->node_type->kind == TYPE_FLOAT32) ||
                 (expr->children[0]->node_type && expr->children[0]->node_type->kind == TYPE_FLOAT32) ||
                 (expr->children[1]->node_type && expr->children[1]->node_type->kind == TYPE_FLOAT32)) &&
                expr->value && (strcmp(expr->value, "+") == 0 || strcmp(expr->value, "-") == 0 ||
                                strcmp(expr->value, "*") == 0 || strcmp(expr->value, "/") == 0 ||
                                strcmp(expr->value, "%") == 0 ||
                                strcmp(expr->value, "<") == 0 || strcmp(expr->value, "<=") == 0 ||
                                strcmp(expr->value, ">") == 0 || strcmp(expr->value, ">=") == 0 ||
                                strcmp(expr->value, "==") == 0 || strcmp(expr->value, "!=") == 0)) {
                /* #2151: an f32 operand makes the operation a C float one,
                 * so a float literal on the other side (bare, or under a
                 * unary minus) is emitted as a float constant. The
                 * typechecker retypes such literals where it types the
                 * expression; this is the authority for every context —
                 * `return v * 0.5` reaches the statement walker and not
                 * infer_binary_type, and a `v * -0.5` there reaches neither
                 * literal rule (the early pass types the unary node as the
                 * literal's double), so the decision is made from the
                 * operands, retyping the unary node with its literal. A comparison
                 * takes it too: `v < 0.5` compares floats. */
                for (int k = 0; k < 2; k++) {
                    ASTNode* opnd = expr->children[k];
                    ASTNode* lit = opnd;
                    if (lit && lit->type == AST_UNARY_EXPRESSION && lit->child_count == 1 &&
                        lit->value && (strcmp(lit->value, "-") == 0 || strcmp(lit->value, "+") == 0))
                        lit = lit->children[0];
                    if (lit && lit->type == AST_LITERAL && lit->node_type &&
                        lit->node_type->kind == TYPE_FLOAT) {
                        lit->node_type->kind = TYPE_FLOAT32;
                        if (opnd != lit && opnd->node_type && opnd->node_type->kind == TYPE_FLOAT)
                            opnd->node_type->kind = TYPE_FLOAT32;
                    }
                }
            }
            /* #2428: an operator on an eight-lane value is a call to its
             * _ae_f32x8_* / _ae_i32x8_* helper, never C's operator: without
             * AVX2 the type is a struct of two halves, which C's operators do
             * not apply to (see the typedefs in codegen.c). With AVX2 the
             * helper is the operator. A scalar operand splats, as it does for
             * the four-lane types, which keep C's operators: their width is
             * native on every target. */
            /* #3524: `/` and `%` on integer lanes take the scalar rules lane
             * by lane, unless a constant scalar divisor keeps C's operator,
             * which the paths below write. */
            if (expr->child_count >= 2 && expr->value) {
                TypeKind ldk = lane_int_div_kind(expr->value, expr->children[0]->node_type,
                                                 expr->children[1]->node_type);
                if (ldk != TYPE_UNKNOWN &&
                    emit_lane_int_div(gen, expr->value, expr->children[0], NULL, ldk,
                                      expr->children[1], expr))
                    break;
            }
            if (expr->child_count >= 2 && expr->value) {
                static const char* const lane8_ops[11][2] = {
                    {"+", "add"}, {"-", "sub"}, {"*", "mul"}, {"/", "div"}, {"%", "mod"},
                    {"<", "lt"}, {"<=", "le"}, {">", "gt"}, {">=", "ge"}, {"==", "eq"}, {"!=", "ne"}
                };
                const char* lane8_fn = NULL;
                for (int k = 0; k < 11; k++)
                    if (strcmp(expr->value, lane8_ops[k][0]) == 0) lane8_fn = lane8_ops[k][1];
                Type* lt8 = expr->children[0]->node_type;
                Type* rt8 = expr->children[1]->node_type;
                /* #4081: f64x4 and i64x4 too, every 256-bit lane type. */
                TypeKind vk8 = TYPE_UNKNOWN;
                if (lt8 && lane_wide_prefix(lt8->kind)) vk8 = lt8->kind;
                else if (rt8 && lane_wide_prefix(rt8->kind)) vk8 = rt8->kind;
                if (lane8_fn && vk8 != TYPE_UNKNOWN) {
                    const char* pfx = lane_wide_prefix(vk8);
                    const char* scalar_cast = lane_wide_scalar(vk8);
                    fprintf(gen->output, "_ae_%s_%s(", pfx, lane8_fn);
                    for (int k = 0; k < 2; k++) {
                        Type* ot = expr->children[k]->node_type;
                        if (k) fprintf(gen->output, ", ");
                        if (ot && ot->kind == vk8) {
                            generate_expression(gen, expr->children[k]);
                        } else {
                            fprintf(gen->output, "_ae_%s_splat((%s)(", pfx, scalar_cast);
                            generate_expression(gen, expr->children[k]);
                            fprintf(gen->output, "))");
                        }
                    }
                    fprintf(gen->output, ")");
                    break;
                }
                /* A scalar beside a four-lane (or two-lane) value splats, as
                 * the language reference says. C's vector extensions splat a
                 * scalar operand only when it converts to the element type
                 * without loss: a literal passes that test as a constant,
                 * but a `float` (C double) VARIABLE beside an f32x4 is
                 * rejected by clang and GCC alike ("implicit conversion would
                 * cause truncation"). Convert the scalar to the element type
                 * first; the typechecker has already decided the pairing is
                 * legal (it rejects a scalar of another kind). */
                TypeKind vk4 = TYPE_UNKNOWN;
                int scalar_side = -1;
                for (int k = 0; k < 2; k++) {
                    Type* vt = expr->children[k]->node_type;
                    Type* st = expr->children[1 - k]->node_type;
                    if (vt && st && lane_element_c_type(vt->kind) &&
                        is_scalar_splat_kind(st->kind)) {
                        vk4 = vt->kind;
                        scalar_side = 1 - k;
                        break;
                    }
                }
                if (lane8_fn && vk4 != TYPE_UNKNOWN) {
                    fprintf(gen->output, "(");
                    for (int k = 0; k < 2; k++) {
                        if (k) fprintf(gen->output, " %s ", expr->value);
                        if (k == scalar_side) {
                            fprintf(gen->output, "((%s)(", lane_element_c_type(vk4));
                            generate_expression(gen, expr->children[k]);
                            fprintf(gen->output, "))");
                        } else {
                            generate_expression(gen, expr->children[k]);
                        }
                    }
                    fprintf(gen->output, ")");
                    break;
                }
            }
            if (expr->child_count >= 2) {
                // #1046 bit_set operators lower to bitwise ops on the backing
                // `unsigned long long`. Handled before the generic paths since a
                // bit_set must never fall through to numeric `<=`/`-` semantics.
                // `==`/`!=` are left to the default integer compare (which is
                // exactly set equality). Subset/superset bind each operand once
                // through a temporary so a side-effecting operand (e.g. a
                // call returning a set) is evaluated exactly once.
                if (expr->value) {
                    ASTNode* L = expr->children[0];
                    ASTNode* R = expr->children[1];
                    int l_bs = L->node_type && L->node_type->kind == TYPE_BITSET;
                    int r_bs = R->node_type && R->node_type->kind == TYPE_BITSET;
                    if (strcmp(expr->value, "in") == 0 && r_bs) {
                        // member in set -> test the member's bit
                        fprintf(gen->output, "((((");
                        generate_expression(gen, R);
                        fprintf(gen->output, ") >> (");
                        generate_expression(gen, L);
                        fprintf(gen->output, ")) & 1ULL) != 0)");
                        break;
                    }
                    if (l_bs || r_bs) {
                        if (strcmp(expr->value, "+") == 0) {          // union
                            fprintf(gen->output, "(");
                            generate_expression(gen, L);
                            fprintf(gen->output, " | ");
                            generate_expression(gen, R);
                            fprintf(gen->output, ")");
                            break;
                        }
                        if (strcmp(expr->value, "-") == 0) {          // difference
                            fprintf(gen->output, "(");
                            generate_expression(gen, L);
                            fprintf(gen->output, " & ~(");
                            generate_expression(gen, R);
                            fprintf(gen->output, "))");
                            break;
                        }
                        if (strcmp(expr->value, "<=") == 0 ||
                            strcmp(expr->value, ">=") == 0) {         // subset/superset
                            int subset = strcmp(expr->value, "<=") == 0;
                            TempSeq s;
                            seq_open(gen, &s);
                            const char* a = seq_let(gen, &s, "unsigned long long", "_ae_bsa");
                            fprintf(gen->output, "(");
                            generate_expression(gen, L);
                            fprintf(gen->output, ")");
                            seq_next(gen, &s);
                            const char* b = seq_let(gen, &s, "unsigned long long", "_ae_bsb");
                            fprintf(gen->output, "(");
                            generate_expression(gen, R);
                            fprintf(gen->output, ")");
                            seq_next(gen, &s);
                            fprintf(gen->output, "(%s & %s) == %s", a, b, subset ? a : b);
                            seq_close(gen, &s);
                            break;
                        }
                    }
                }
                // #340: equality against `none` / between optionals. A struct
                // `==` is invalid C, so compare the `has` flag (and value).
                if (expr->value && (strcmp(expr->value, "==") == 0 ||
                                    strcmp(expr->value, "!=") == 0)) {
                    ASTNode* L = expr->children[0];
                    ASTNode* R = expr->children[1];
                    /* #3062: a closure against `null` asks whether it holds
                     * a function: its function pointer, NULL in a zero slot
                     * and in the empty closure `c = null` stores. A closure
                     * is a struct, which C's `==` does not take. One the
                     * operand makes (a call's result, a literal) holds a
                     * reference the comparison releases once it is read. */
                    ASTNode* clo = NULL;
                    Type* lct = L->node_type;
                    Type* rct = R->node_type;
                    if (R->type == AST_NULL_LITERAL && lct && lct->kind == TYPE_FUNCTION &&
                        !lct->is_fnptr)
                        clo = L;
                    else if (L->type == AST_NULL_LITERAL && rct && rct->kind == TYPE_FUNCTION &&
                             !rct->is_fnptr)
                        clo = R;
                    if (clo) {
                        int eq = strcmp(expr->value, "==") == 0;
                        /* A condition's opener already parenthesises it, as
                         * for every other `==` below: `if (((c).fn == 0))`
                         * trips clang's default -Wparentheses-equality on
                         * every `if c == null`. The closure operand is no
                         * condition of its own. */
                        int skip_parens = gen->in_condition;
                        gen->in_condition = 0;
                        if (closure_value_is_fresh(gen, clo)) {
                            fprintf(gen->output, "(%s_aether_closure_holds_take(", eq ? "!" : "");
                            generate_expression(gen, clo);
                            fprintf(gen->output, "))");
                        } else {
                            fprintf(gen->output, skip_parens ? "(" : "((");
                            generate_expression(gen, clo);
                            fprintf(gen->output, ").fn %s 0%s", eq ? "==" : "!=", skip_parens ? "" : ")");
                        }
                        break;
                    }
                    int l_none = L->type == AST_NONE_LITERAL;
                    int r_none = R->type == AST_NONE_LITERAL;
                    int l_opt  = L->node_type && L->node_type->kind == TYPE_OPTIONAL;
                    int r_opt  = R->node_type && R->node_type->kind == TYPE_OPTIONAL;
                    int is_eq  = strcmp(expr->value, "==") == 0;
                    if ((l_opt && r_none) || (r_opt && l_none)) {
                        // `x == none` -> !x.has ;  `x != none` -> x.has
                        ASTNode* opt = l_opt ? L : R;
                        int opt_closure = call_returns_owned_opt_closure(gen, opt);
                        if (is_owned_opt_string_call(gen, opt) || opt_closure) {
                            /* #2750: the call's string is the comparison's
                             * to free once the flag is read. #3078: so is a
                             * `fn?` call's closure, its environment. */
                            TempSeq s;
                            seq_open(gen, &s);
                            const char* on = seq_let(gen, &s, get_c_type(opt->node_type), "_ae_on");
                            generate_expression(gen, opt);
                            seq_next(gen, &s);
                            const char* onv = seq_let(gen, &s, "int", "_ae_onv");
                            fprintf(gen->output, "%s%s.has", is_eq ? "!" : "", on);
                            seq_next(gen, &s);
                            fprintf(gen->output,
                                    opt_closure
                                        ? "%s.has ? _aether_closure_env_release(%s.val.env) : (void)0"
                                        : "%s.has ? aether_heap_str_free((void*)%s.val) : (void)0",
                                    on, on);
                            seq_next(gen, &s);
                            fprintf(gen->output, "%s", onv);
                            seq_close(gen, &s);
                            break;
                        }
                        fprintf(gen->output, "(%s(", is_eq ? "!" : "");
                        generate_expression(gen, opt);
                        fprintf(gen->output, ").has)");
                        break;
                    }
                    if (l_opt && r_opt) {
                        // equal iff same presence and (when present) equal value.
                        // The value compare must match the element type: a plain
                        // C `==` is right for scalars but a POINTER compare for
                        // `string?` — two distinct string objects with equal
                        // bytes would wrongly test unequal (and, since a
                        // string-valued `.val` is `const char*` carrying an
                        // AetherString header, `==` isn't even a meaningful C
                        // comparison). For string element types, compare by
                        // length and bytes through string_equals, exactly as the
                        // ordinary string-comparison path below does (#2515).
                        Type* elem = L->node_type ? L->node_type->element_type : NULL;
                        int str_val = elem && elem->kind == TYPE_STRING;
                        TempSeq s;
                        fprintf(gen->output, "(");
                        seq_open(gen, &s);
                        const char* l = seq_let(gen, &s, get_c_type(L->node_type), "_ae_ol");
                        generate_expression(gen, L);
                        seq_next(gen, &s);
                        const char* r = seq_let(gen, &s, get_c_type(R->node_type), "_ae_or");
                        generate_expression(gen, R);
                        seq_next(gen, &s);
                        if (str_val) {
                            /* #2750: an owned `string?` call's string is
                             * freed once compared. */
                            const char* lrv = seq_let(gen, &s, "int", "_ae_olrv");
                            fprintf(gen->output,
                                "%s(%s.has == %s.has && (!%s.has || string_equals(%s.val, %s.val)))",
                                is_eq ? "" : "!", l, r, l, l, r);
                            if (is_owned_opt_string_call(gen, L)) {
                                seq_next(gen, &s);
                                fprintf(gen->output, "%s.has ? aether_heap_str_free((void*)%s.val) : (void)0",
                                        l, l);
                            }
                            if (is_owned_opt_string_call(gen, R)) {
                                seq_next(gen, &s);
                                fprintf(gen->output, "%s.has ? aether_heap_str_free((void*)%s.val) : (void)0",
                                        r, r);
                            }
                            seq_next(gen, &s);
                            fprintf(gen->output, "%s", lrv);
                        } else {
                            fprintf(gen->output, "%s(%s.has == %s.has && (!%s.has || %s.val == %s.val))",
                                    is_eq ? "" : "!", l, r, l, l, r);
                        }
                        seq_close(gen, &s);
                        fprintf(gen->output, ")");
                        break;
                    }
                    if ((l_opt && !r_none) || (r_opt && !l_none)) {
                        /* #2829: an optional and a bare value compare as the
                         * value wrapped into the optional would (`lo == 3` as
                         * `lo == some(3)`): equal when present with an equal
                         * value, a string? by its contents. Both operands are
                         * evaluated, in source order. An owned string? call's
                         * string is freed once compared; a fresh string
                         * operand is the comparison's temporary, released by
                         * the operand rule at the top of this case (#3549). */
                        ASTNode* opt = l_opt ? L : R;
                        ASTNode* bare = l_opt ? R : L;
                        Type* elem = opt->node_type->element_type;
                        if (elem && elem->kind == TYPE_FUNCTION && !elem->is_fnptr &&
                            bare->type == AST_NULL_LITERAL) {
                            /* #3077: `o == null` on a `fn?` is `o == some(null)`:
                             * present, holding the empty closure, whose function
                             * pointer is compared as #3062 compares a closure's
                             * (a closure meets nothing else, the checker says). */
                            TempSeq s;
                            fprintf(gen->output, "(");
                            seq_open(gen, &s);
                            const char* o = seq_let(gen, &s, get_c_type(opt->node_type), "_ae_ol");
                            generate_expression(gen, opt);
                            seq_next(gen, &s);
                            if (call_returns_owned_opt_closure(gen, opt)) {
                                /* #3078: a call's closure is the comparison's
                                 * to give back once it is read. */
                                const char* v = seq_let(gen, &s, "int", "_ae_olv");
                                fprintf(gen->output, "%s(%s.has && %s.val.fn == 0)",
                                        is_eq ? "" : "!", o, o);
                                seq_next(gen, &s);
                                fprintf(gen->output,
                                        "%s.has ? _aether_closure_env_release(%s.val.env) : (void)0",
                                        o, o);
                                seq_next(gen, &s);
                                fprintf(gen->output, "%s", v);
                            } else {
                                fprintf(gen->output, "%s(%s.has && %s.val.fn == 0)",
                                        is_eq ? "" : "!", o, o);
                            }
                            seq_close(gen, &s);
                            fprintf(gen->output, ")");
                            break;
                        }
                        int str_val = elem && elem->kind == TYPE_STRING;
                        Type* bt = bare->node_type && bare->node_type->kind != TYPE_UNKNOWN
                                   ? bare->node_type : elem;
                        int drain_opt = str_val && is_owned_opt_string_call(gen, opt);
                        const char* o = NULL;
                        const char* v = NULL;
                        TempSeq s;
                        fprintf(gen->output, "(");
                        seq_open(gen, &s);
                        for (int side = 0; side < 2; side++) {
                            ASTNode* e = side == 0 ? L : R;
                            if (e == opt) {
                                o = seq_let(gen, &s, get_c_type(opt->node_type), "_ae_ol");
                                generate_expression(gen, opt);
                            } else {
                                v = seq_let(gen, &s, str_val ? "const char*" : get_c_type(bt), "_ae_ov");
                                generate_expression(gen, bare);
                            }
                            seq_next(gen, &s);
                        }
                        const char* res = seq_let(gen, &s, "int", "_ae_oe");
                        if (str_val)
                            fprintf(gen->output, "%s(%s.has && string_equals(%s.val, %s))",
                                    is_eq ? "" : "!", o, o, v);
                        else
                            fprintf(gen->output, "%s(%s.has && %s.val == %s)",
                                    is_eq ? "" : "!", o, o, v);
                        if (drain_opt) {
                            seq_next(gen, &s);
                            fprintf(gen->output, "%s.has ? aether_heap_str_free((void*)%s.val) : (void)0",
                                    o, o);
                        }
                        seq_next(gen, &s);
                        fprintf(gen->output, "%s", res);
                        seq_close(gen, &s);
                        fprintf(gen->output, ")");
                        break;
                    }
                }
                int skip_parens = gen->in_condition;
                gen->in_condition = 0;

                int is_assignment = (expr->value && strcmp(expr->value, "=") == 0);

                // String comparison, not pointer ==: by length and bytes
                // (binary_is_string_compare says when, the
                // emit_string_compare_* pair how). A ptr-vs-ptr opaque-
                // handle comparison stays a bare pointer compare (the
                // else-branch below).
                int is_string_cmp = binary_is_string_compare(expr);

                if (is_string_cmp) {
                    /* A fresh string operand (`string.substring(s, i, j) ==
                     * "lit"`, an interpolation, an `or` over a heap value
                     * slot) is the comparison's temporary, held and released
                     * by the operand rule at the top of this case (#3549):
                     * here it is read by name. */
                    if (!skip_parens) fprintf(gen->output, "(");
                    emit_string_compare_open(gen, expr->value);
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", ");
                    generate_expression(gen, expr->children[1]);
                    emit_string_compare_close(gen, expr->value);
                    if (!skip_parens) fprintf(gen->output, ")");
                } else if (is_assignment && expr->children[0] &&
                           expr->children[0]->type == AST_MEMBER_ACCESS &&
                           aether_c_struct_overlay_lhs(expr->children[0])) {
                    /* #891 @c_struct overlay write (incl. nested `s.a.b = v`):
                     * flatten to overlay-pointer root + dotted path, emit
                     * aether_mem_set_<width> at the cumulative offset. The
                     * parser lands a member-access store as a binary-`=`. */
                    const char* cpath = NULL;
                    ASTNode* root = aether_c_struct_chain(expr->children[0], &cpath);
                    const char* sname = root->node_type->element_type->struct_name;
                    long off = 0; const char* width = NULL;
                    if (!skip_parens) fprintf(gen->output, "(");
                    if (aether_c_struct_resolve(sname, cpath, &off, &width) && width) {
                        fprintf(gen->output, "aether_mem_set_%s((void*)(", width);
                        emit_ptr_checked(gen, root, cpath, root);
                        fprintf(gen->output, "), %ld, ", off);
                        generate_expression(gen, expr->children[1]);
                        fprintf(gen->output, ")");
                    } else {
                        fprintf(gen->output, "/* @c_struct: unknown field %s.%s */0",
                                sname, cpath);
                    }
                    if (!skip_parens) fprintf(gen->output, ")");
                } else if (is_assignment && expr->children[0] &&
                           expr->children[0]->type == AST_MEMBER_ACCESS &&
                           expr->children[0]->value &&
                           aether_bitstruct_base_name(expr->children[0])) {
                    /* #1132 bitstruct field write as an EXPRESSION. The parser
                     * lands a member-access store as a binary-`=`, so this is the
                     * path an ordinary `b.f = v` statement actually takes (the
                     * AST_ASSIGNMENT site in codegen_stmt.c catches the other
                     * shape). Read-modify-write on the backing word:
                     *   (b = (b & ~(mask << lo)) | ((v & mask) << lo))
                     * The RHS is masked BEFORE shifting so an over-wide value
                     * truncates to its own field instead of corrupting the
                     * neighbours. */
                    ASTNode* macc = expr->children[0];
                    ASTNode* base = macc->children[0];
                    const char* bname = aether_bitstruct_base_name(macc);
                    int lo = 0, hi = 0, is_bool = 0;
                    const char* backing = NULL;
                    if (!skip_parens) fprintf(gen->output, "(");
                    if (aether_bitstruct_resolve(bname, macc->value, &lo, &hi,
                                                 &is_bool, &backing)) {
                        unsigned long long mask = aether_bitstruct_mask(lo, hi);
                        generate_expression(gen, base);
                        fprintf(gen->output, " = (%s)((",
                                backing ? backing : "unsigned char");
                        generate_expression(gen, base);
                        fprintf(gen->output, " & ~(0x%llxULL << %d)) | ((((unsigned long long)(",
                                mask, lo);
                        generate_expression(gen, expr->children[1]);
                        fprintf(gen->output, ")) & 0x%llxULL) << %d))", mask, lo);
                    } else {
                        fprintf(gen->output, "/* bitstruct: unknown field %s.%s */0",
                                bname, macc->value);
                    }
                    if (!skip_parens) fprintf(gen->output, ")");
                } else if (is_literal_float_div_by_zero(expr)) {
                    /* #2799: `1.0 / 0.0`, a constant division by zero cl.exe
                     * refuses (C2124); _AE_FDIV0 is the same value under every
                     * compiler, given the zero's sign: `-0.0` is a negative
                     * zero, `-0` an int's 0 (#2799 review). */
                    const ASTNode* z = expr->children[1];
                    int neg = z->type == AST_UNARY_EXPRESSION && z->child_count == 1 &&
                              z->children[0]->node_type &&
                              z->children[0]->node_type->kind == TYPE_FLOAT;
                    fprintf(gen->output, "_AE_FDIV0(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", %d)", neg ? -1 : 1);
                } else if (!is_assignment && expr->value && !strcmp(expr->value, "+") &&
                           emit_shift_add(gen, expr)) {
                    /* A wrapping multiply-add with a shiftable constant. */
                } else if (!is_assignment && expr->value && !strcmp(expr->value, "%") &&
                           emit_serial_remainder(gen, expr)) {
                    /* A loop-carried scalar remainder with a constant divisor. */
                } else if (!is_assignment && emit_mixed_sign_compare(gen, expr)) {
                    /* A signed integer compared with a uint32 or uint64, by
                     * value rather than by C's conversion. */
                } else if (!is_assignment &&
                           emit_int_edge_op(gen, expr->value, expr->children[0], NULL,
                                            expr->children[0]->node_type, expr->children[1],
                                            expr->node_type, expr)) {
                    /* #3524: an integer `/`, `%`, `<<` or `>>` C leaves
                     * undefined for some values, with Java's rules. */
                } else if (!is_assignment && expr->value && strcmp(expr->value, "%") == 0 &&
                           emit_float_rem(gen, expr->children[0], NULL, expr->children[1],
                                          expr->node_type)) {
                    /* #3577: a float `%`, which C has no operator for. */
                } else {
                    if (!skip_parens) fprintf(gen->output, "(");

                    // Detect ptr/int mixed comparisons and cast ptr to intptr_t
                    // to suppress -Wpointer-integer-compare warnings.
                    // Common case: list.get() returns void*, compared to int literal.
                    int is_comparison = expr->value && (
                        strcmp(expr->value, "==") == 0 || strcmp(expr->value, "!=") == 0 ||
                        strcmp(expr->value, "<") == 0  || strcmp(expr->value, ">") == 0  ||
                        strcmp(expr->value, "<=") == 0 || strcmp(expr->value, ">=") == 0);
                    Type* ltype = expr->children[0]->node_type;
                    Type* rtype = expr->children[1]->node_type;
                    int lhs_is_ptr = ltype && ltype->kind == TYPE_PTR;
                    int rhs_is_ptr = rtype && rtype->kind == TYPE_PTR;
                    int lhs_is_int = ltype && (ltype->kind == TYPE_INT || ltype->kind == TYPE_INT64);
                    int rhs_is_int = rtype && (rtype->kind == TYPE_INT || rtype->kind == TYPE_INT64);
                    int ptr_int_cmp = is_comparison && ((lhs_is_ptr && rhs_is_int) || (rhs_is_ptr && lhs_is_int));

                    if (is_assignment) {
                        gen->generating_lvalue = 1;
                    }
                    int duration_ratio = expr->value && strcmp(expr->value, "/") == 0 &&
                        ltype && rtype && ltype->kind == TYPE_DURATION && rtype->kind == TYPE_DURATION;
                    /* #697: a 64-bit integer arithmetic/bitwise/shift op whose
                     * operand is a narrower 32-bit int must compute in 64-bit,
                     * or C promotes the operand in 32-bit and sign-extends it
                     * into the high half (e.g. `byte << 24` polluting a uint64).
                     * The typechecker (propagate_int_width_64) already re-typed
                     * computed sub-expressions; here we cast narrow leaf/value
                     * operands at the use site. Not for assignment (the `=`
                     * conversion is handled by the LHS type) or comparisons
                     * (bool result). */
                    const char* wide_cast = NULL;
                    if (!is_assignment && expr->node_type &&
                        (expr->node_type->kind == TYPE_INT64 ||
                         expr->node_type->kind == TYPE_UINT64)) {
                        wide_cast = (expr->node_type->kind == TYPE_UINT64)
                                    ? "(uint64_t)" : "(int64_t)";
                    }
                    #define AE_IS_NARROW_INT(t) ((t) && ((t)->kind == TYPE_INT || \
                        (t)->kind == TYPE_BYTE || (t)->kind == TYPE_UINT32 || \
                        (t)->kind == TYPE_UINT16 || (t)->kind == TYPE_UINT8))
                    /* #2799: `p + n` / `p - n` / `p - q` on a bare `ptr`
                     * (C's `void*`) counts bytes. That is GNU C, arithmetic
                     * on `void*`, which cl.exe refuses (C2036); through
                     * `char*` it is standard C and the same bytes. A typed
                     * `*T` keeps C's scaling and is not touched. */
                    #define AE_IS_OFFSET(t) ((t) && ((t)->kind == TYPE_INT || \
                        (t)->kind == TYPE_INT64 || (t)->kind == TYPE_UINT64 || \
                        (t)->kind == TYPE_UINT32 || (t)->kind == TYPE_UINT16 || \
                        (t)->kind == TYPE_UINT8 || (t)->kind == TYPE_BYTE))
                    int arith_op = !is_assignment && expr->value &&
                        (strcmp(expr->value, "+") == 0 || strcmp(expr->value, "-") == 0);
                    /* #3299: a slice decays to its element pointer
                     * (AST_SLICE_TO_PTR emits a typed `T*`), so `s + n` is
                     * element `n`, as for a `T[N]` array and as documented;
                     * only a bare `ptr` counts bytes. */
                    int lhs_void = arith_op && lhs_is_ptr && !ltype->element_type &&
                                   expr->children[0]->type != AST_SLICE_TO_PTR;
                    int rhs_void = arith_op && rhs_is_ptr && !rtype->element_type &&
                                   expr->children[1]->type != AST_SLICE_TO_PTR;
                    /* A difference of a bare `ptr` and a slice counts bytes
                     * on both sides, as two bare pointers do. */
                    if (lhs_void && rhs_is_ptr && !rhs_void && !rtype->element_type) rhs_void = 1;
                    if (rhs_void && lhs_is_ptr && !lhs_void && !ltype->element_type) lhs_void = 1;
                    int void_arith = (lhs_void && (AE_IS_OFFSET(rtype) || rhs_void)) ||
                                     (rhs_void && AE_IS_OFFSET(ltype) &&
                                      strcmp(expr->value, "+") == 0);
                    #undef AE_IS_OFFSET
                    int void_result = void_arith && !(lhs_void && rhs_void);
                    if (void_result) fprintf(gen->output, "(void*)(");
                    int left_prefixed = duration_ratio || (ptr_int_cmp && lhs_is_ptr) ||
                                        (wide_cast && AE_IS_NARROW_INT(ltype)) ||
                                        (void_arith && lhs_void);
                    if (void_arith && lhs_void) fprintf(gen->output, "(char*)(");
                    if (duration_ratio) fprintf(gen->output, "(double)");
                    if (ptr_int_cmp && lhs_is_ptr) fprintf(gen->output, "(intptr_t)");
                    if (wide_cast && AE_IS_NARROW_INT(ltype)) fprintf(gen->output, "%s", wide_cast);
                    /* A chain link keeps its own brackets only when a cast
                     * was prefixed to it, so the cast still covers the
                     * whole link. The skip rides the flag an if/while
                     * condition uses for the same purpose. */
                    if (!is_assignment && !left_prefixed && left_operand_is_chain_link(expr)) {
                        gen->in_condition = 1;
                    }
                    generate_expression(gen, expr->children[0]);
                    gen->in_condition = 0;
                    if (void_arith && lhs_void) fprintf(gen->output, ")");
                    if (is_assignment) {
                        gen->generating_lvalue = 0;
                    }

                    fprintf(gen->output, " %s ", get_c_operator(expr->value));
                    if (duration_ratio) fprintf(gen->output, "(double)");
                    if (ptr_int_cmp && rhs_is_ptr) fprintf(gen->output, "(intptr_t)");
                    /* fn ↔ ptr coercion at struct-field assignment.
                     * Mirror of the call-site coercion path. The
                     * parser lands `h.cb = c` as
                     * AST_BINARY_EXPRESSION (op="="). When the LHS
                     * is a `ptr`-typed value and the RHS is a `fn`-
                     * shaped value (is_fnptr=0), wrap the RHS in
                     * _aether_box_closure(...) so the closure
                     * round-trips through the field with the env
                     * slot intact. A bare named function is stored as
                     * its code address (#2890, emit_closure_into_ptr). */
                    int assign_box = 0;
                    /* #1240: a C-owned struct's field is the exception to all
                     * the boxing below. C calls through it directly, so it gets
                     * the function's real address, cast to whatever type the
                     * header declared for that field. __typeof__ names that type
                     * exactly, which no cast synthesised from the Aether side
                     * can do (`ptr` is not `const void*`), and it does not
                     * evaluate its operand, so re-emitting the LHS inside it is
                     * side-effect free. */
                    int assign_c_fnptr_field =
                        is_assignment &&
                        bare_top_level_fn(gen, expr->children[1]) != NULL &&
                        member_field_is_c_owned(gen, expr->children[0]);
                    if (is_assignment && lhs_is_ptr && !assign_c_fnptr_field)
                        assign_box = fn_value_into_ptr(gen, expr->children[1]);
                    if (assign_c_fnptr_field) {
                        fprintf(gen->output, "(__typeof__(");
                        generate_expression(gen, expr->children[0]);
                        fprintf(gen->output, "))");
                        generate_expression(gen, expr->children[1]);
                    } else if (assign_box) {
                        /* The box is a holder like a `fn` field (#2525): it
                         * keeps a reference of its own to the env, taken
                         * as emit_closure_take takes one (a fresh literal's
                         * is adopted, a view of a local or a parameter is
                         * retained, #2528). The caller releases its own
                         * reference after the call; boxed without one, that
                         * release freed the env the field still pointed at
                         * (aether-ui asks/aether-closure-drain-through-fn-store.md). */
                        emit_closure_into_ptr(gen, expr->children[1]);
                    } else if (is_assignment && rtype && rtype->kind == TYPE_STRING &&
                               expr->children[0]->type == AST_ARRAY_ACCESS &&
                               expr->children[0]->child_count > 0 &&
                               (expr->children[0]->children[0]->type == AST_PTR_AS_ARRAY_CAST ||
                                expr_is_c_view_of_slice(gen, expr->children[0]->children[0]))) {
                        /* R4: a `string[]` view of a `ptr` is C's memory, a
                         * `const char**` C reads (Vulkan's extension names):
                         * a string stored through it is its characters. */
                        emit_string_as_c_chars(gen, expr->children[1]);
                    } else if (is_assignment && ltype && ltype->kind == TYPE_OPTIONAL &&
                               (expr->children[0]->type == AST_MEMBER_ACCESS ||
                                expr->children[0]->type == AST_ARRAY_ACCESS)) {
                        /* #2820: a store into an optional field takes the
                         * value as an optional binding does, a bare value
                         * wrapped and `none` the empty one; so does a store
                         * into an element of an array of optionals. */
                        emit_optional_coerced(gen, expr->children[1], ltype);
                    } else if (is_assignment && ltype && ltype->kind == TYPE_SUM &&
                               needs_sum_coerce(expr->children[1], ltype)) {
                        /* #2985: a store into a sum place wraps a variant. */
                        emit_sum_coerced(gen, expr->children[1], ltype);
                    } else if (is_assignment && emit_float_to_int(gen, expr->children[1], ltype)) {
                        /* #3524: a float stored into an integer place
                         * saturates, as `v as int` does. */
                    } else {
                        if (wide_cast && AE_IS_NARROW_INT(rtype)) fprintf(gen->output, "%s", wide_cast);
                        if (void_arith && rhs_void) fprintf(gen->output, "(char*)(");
                        generate_expression(gen, expr->children[1]);
                        if (void_arith && rhs_void) fprintf(gen->output, ")");
                    }
                    #undef AE_IS_NARROW_INT
                    if (void_result) fprintf(gen->output, ")");
                    if (!skip_parens) fprintf(gen->output, ")");
                }
            }
            break;
            
        case AST_UNARY_EXPRESSION:
            if (expr->child_count >= 1 && expr->value && strcmp(expr->value, "move") == 0) {
                ASTNode* operand = expr->children[0];
                if (operand && operand->type == AST_IDENTIFIER && operand->value &&
                    tc_type_is_owned(operand->node_type)) {
                    /* #3142: an owned pointer leaves the place it is moved
                     * from (a local, a binding, a state field `self->x`)
                     * holding nothing, so that place's release skips it. */
                    fprintf(gen->output, "aether_owned_take((void**)&(");
                    generate_expression(gen, operand);
                    fprintf(gen->output, "))");
                } else if (operand && operand->type == AST_IDENTIFIER && operand->value) {
                    const char* var_name = safe_value_name(operand->value);
                    const char* ctype = order_c11_type(operand);
                    if (!ctype) ctype = "void*";
                    TempSeq s;
                    seq_open(gen, &s);
                    const char* tmp = seq_let(gen, &s, ctype, "_ae_move_tmp");
                    fprintf(gen->output, "%s", var_name);
                    seq_next(gen, &s);
                    fprintf(gen->output, "%s = 0", var_name);
                    seq_next(gen, &s);
                    fprintf(gen->output, "%s", tmp);
                    seq_close(gen, &s);
                } else {
                    generate_expression(gen, operand);
                }
                break;
            }
            /* #2428: `-v` / `~m` on an eight-lane value, through its helper
             * (the halves form is a struct; see the binary case). */
            if (expr->child_count >= 1 && expr->value && expr->children[0]->node_type &&
                lane_wide_prefix(expr->children[0]->node_type->kind) &&
                (strcmp(expr->value, "-") == 0 || strcmp(expr->value, "~") == 0)) {
                const char* pfx = lane_wide_prefix(expr->children[0]->node_type->kind);
                fprintf(gen->output, "_ae_%s_%s(", pfx, expr->value[0] == '-' ? "neg" : "not");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, ")");
                break;
            }
            /* #3772: `++` / `--` on an atomic state field, a relaxed load
             * and a release store; postfix yields the old value, prefix the
             * new. `&` takes the field's address, as before: the field is a
             * place there, not the value AETHER_STATE_LOAD reads. */
            if (expr->child_count >= 1 && expr->value && expr->children[0] &&
                expr->children[0]->type == AST_IDENTIFIER &&
                !strcmp(expr->value, "&") && actor_state_atomic_bits(gen, expr->children[0]->value)) {
                fprintf(gen->output, "(&%s->%s)",
                        gen->state_self_alias ? gen->state_self_alias : "self",
                        expr->children[0]->value);
                break;
            }
            if (expr->child_count >= 1 && expr->value && expr->children[0] &&
                expr->children[0]->type == AST_IDENTIFIER &&
                (!strcmp(expr->value, "++") || !strcmp(expr->value, "--"))) {
                int bits = actor_state_atomic_bits(gen, expr->children[0]->value);
                if (bits) {
                    fprintf(gen->output, "aether_state_step%d(&%s->%s, %s, %d)", bits,
                            gen->state_self_alias ? gen->state_self_alias : "self",
                            expr->children[0]->value, expr->value[0] == '+' ? "1" : "-1",
                            annotation_has_marker(expr->annotation, "postfix") ? 1 : 0);
                    break;
                }
            }
            /* #2457: postfix `i++` / `i--` yields the old value, so it must
             * reach C as postfix too, not as the prefix form. */
            if (expr->child_count >= 1 && annotation_has_marker(expr->annotation, "postfix")) {
                fprintf(gen->output, "((");
                generate_step_operand(gen, expr);
                fprintf(gen->output, ")%s)", get_c_operator(expr->value));
                break;
            }
            if (expr->child_count >= 1) {
                // Wrap the entire unary expression in parens: (!x) not !(x).
                // This prevents GCC -Wlogical-not-parentheses when the unary
                // result is compared: (!x) != y  instead of  !x != y.
                fprintf(gen->output, "(%s(", get_c_operator(expr->value));
                generate_step_operand(gen, expr);
                fprintf(gen->output, "))");
            }
            break;
            
        case AST_FUNCTION_CALL:
            /* `sandbox.enforce(perms, foo) { ... }` with trusted names: tag the
             * push the call is about to make with its site, so a trusted call
             * in the block can find the level to drop back to. The args are
             * evaluated after the tag is set, but only a push consumes it, and
             * enforce's own push is the first one it reaches. */
            if (gen->uses_sandbox && expr != g_sandbox_site_wrapping) {
                int site = sandbox_trust_site_of_enforce(expr);
                if (site) {
                    const ASTNode* saved_site = g_sandbox_site_wrapping;
                    g_sandbox_site_wrapping = expr;
                    fprintf(gen->output, "(aether_sandbox_tag_site(&_aether_sandbox_image, %d), ", site);
                    generate_expression(gen, expr);
                    fprintf(gen->output, ")");
                    g_sandbox_site_wrapping = saved_site;
                    break;
                }
            }
            if (expr != gen->trailing_stmt_call && emit_trailing_call_expression(gen, expr)) {
                break;
            }
            /* #2369: memory Aether code allocates with malloc starts zeroed,
             * as a heap.new box does. A struct built in it, however the
             * pointer later reaches its type (`malloc(n) as *T`, or a `ptr`
             * bound first and cast after), then has its fields read by a
             * field store, which releases the value it replaces; malloc left
             * them garbage (#1873). It still returns NULL when out of
             * memory, as the program's own malloc does, and a library call
             * then ends at its next safe point (#3377). */
            if (call_is_c_malloc(gen, expr)) {
                fprintf(gen->output, "_aether_alloc_or_null((size_t)(");
                generate_expression(gen, expr->children[0]);
                fprintf(gen->output, "))");
                break;
            }
            /* heap.free(p) — counterpart to heap.new(T) (issue #564, #790).
             * A POD box owns no heap fields, so a plain free(p) reclaims it.
             * A box whose struct has string fields (#790) routes through the
             * generated `_aether_heap_free_<Name>`, which releases every owned field
             * then frees the box. NULL-safe either way (free(NULL) is a no-op;
             * the typed free early-returns on NULL). One positional arg. */
            if (expr->value && strcmp(expr->value, "heap.free") == 0 &&
                expr->child_count == 1) {
                ASTNode* arg = expr->children[0];
                const char* typed_free = NULL;
                int observable = 0;
                if (arg && arg->node_type && arg->node_type->kind == TYPE_PTR &&
                    arg->node_type->element_type &&
                    arg->node_type->element_type->kind == TYPE_STRUCT &&
                    arg->node_type->element_type->struct_name && gen->program) {
                    const char* sname = arg->node_type->element_type->struct_name;
                    ASTNode* sdef = find_struct_definition_by_name(gen->program, sname);
                    if (sdef && struct_owns_heap_strings(gen, sdef)) typed_free = sname;
                    observable = struct_is_observable(gen, sname);
                }
                if (observable) {
                    /* An @observable box's observers go with it: they hold
                     * closure environments, and an object later allocated at
                     * the same address would inherit them (std.observe). */
                    TempSeq s;
                    seq_open(gen, &s);
                    const char* hf = seq_let(gen, &s, "void*", "_ae_hf");
                    fprintf(gen->output, "(void*)(");
                    generate_expression(gen, arg);
                    fprintf(gen->output, ")");
                    seq_next(gen, &s);
                    fprintf(gen->output, "aether_unobserve_all(%s)", hf);
                    seq_next(gen, &s);
                    if (typed_free)
                        fprintf(gen->output, "_aether_heap_free_%s((%s*)%s)", typed_free, typed_free, hf);
                    else
                        fprintf(gen->output, "free(%s)", hf);
                    seq_close(gen, &s);
                    break;
                }
                if (typed_free) {
                    fprintf(gen->output, "_aether_heap_free_%s(", typed_free);
                } else {
                    fprintf(gen->output, "free(");
                }
                generate_expression(gen, arg);
                fprintf(gen->output, ")");
                break;
            }
            /* #749: dispatch through a function-pointer struct field.
             * The typechecker tagged `recv.field(args)` calls whose
             * `field` is an fn-ptr member with "fnfield_ptr"/"fnfield_val"
             * (receiver is a pointer-to-struct vs a value struct). Emit
             * the indirect call `(recv->field)(args)` / `(recv.field)(args)`
             * — the field already has a real C fn-ptr type (#749 codegen),
             * so no cast is needed. A `string` argument goes as its bytes
             * (generate_fnptr_call_args, #2210). */
            if (expr->annotation && expr->value &&
                strncmp(expr->annotation, "fnfield_", 8) == 0) {
                int is_ptr = strcmp(expr->annotation, "fnfield_ptr") == 0;
                const char* dot = strrchr(expr->value, '.');
                if (dot) {
                    /* Whole receiver path, however long (#2539). */
                    const char* recv = cg_intern_n(expr->value, (size_t)(dot - expr->value));
                    /* Keyword mangling only (safe_value_name): the receiver
                     * is a local and the field is a struct member, neither is
                     * a linker symbol, so the libc-collision rename in
                     * safe_c_name must not apply. It renamed a field spelled
                     * `read` to `ae_read` here while the struct definition
                     * kept `read`, so the emitted C referenced a member that
                     * does not exist (#1251). */
                    const char* recv_c = safe_value_name(recv);
                    const char* field_c = safe_value_name(dot + 1);
                    Type* field_sig = fnptr_field_signature(gen, recv, dot + 1);
                    /* #2586: owned string arguments freed after the call. */
                    ArgDrainWrap fad;
                    fad.ret_ct = field_sig && field_sig->return_type
                                 ? get_c_type(field_sig->return_type) : NULL;
                    fad.ret_type = NULL;
                    fad.have_value = fad.ret_ct && strcmp(fad.ret_ct, "void") != 0;
                    fad.discarded = gen->discard_call_node == expr && !stmt_struct_temp_of(expr);
                    arg_drain_select(gen, expr, 0, NULL, NULL,
                                     !fad.have_value || fad.discarded, &fad, ARG_SEL_CALL);
                    arg_drain_open(gen, expr, &fad);
                    int took = emit_fnptr_take_open(gen, expr);
                    int narrow = gen->discard_call_node != expr && fnptr_returns_bool(field_sig);
                    if (narrow) fprintf(gen->output, "((_Bool)(unsigned char)(");
                    const char* callee = cg_internf("%s%s%s",
                                                    is_ptr ? c_ptr_checked(gen, recv_c, field_c, expr) : recv_c,
                                                    is_ptr ? "->" : ".", field_c);
                    emit_fnptr_null_check(gen, callee, expr);
                    fprintf(gen->output, "%s)(", callee);
                    generate_fnptr_call_args(gen, field_sig, expr, 0);
                    fprintf(gen->output, ")");
                    if (narrow) fprintf(gen->output, "))");
                    emit_fnptr_take_close(gen, took);
                    arg_drain_close(gen, expr, &fad);
                    break;
                }
            }
            if (expr->value) {
                const char* func_name = expr->value;
                /* Dotted source callees (`string.seq_free`) normalised to
                 * the underscored C/registry form for handlers that match
                 * stdlib functions by name. */
                const char* func_name_norm =
                    codegen_normalise_callee(func_name);
                /* Is this the call its statement throws the value of away?
                 * Then the arg-temp drain below treats it as void-yielding,
                 * so heap inline args still free. See discard_call_node in
                 * codegen.h. */
                int ad_call_discarded = gen->discard_call_node == expr;
                /* ...unless the statement keeps it in a struct temporary to
                 * destroy (codegen_stmt.c, `_ae_stmpN = call`): that needs
                 * the value, so the wrap must yield `_ae_ad_r`, not void. */
                if (ad_call_discarded && stmt_struct_temp_of(expr)) ad_call_discarded = 0;

                /* Typed fn-pointer local call: `fp(a, b)` where `fp` was
                 * declared as `fn(T1, T2, ...) -> R` (or initialised from
                 * an `expr as fn(...)` cast). Emit a typed C function-pointer
                 * cast around the stored void* so the C compiler sees the
                 * correct signature. The cast and call are inlined here; no
                 * per-signature shim is needed. A `string` argument goes as
                 * its bytes (#2210).
                 *
                 * This must come BEFORE the by-name builtin dispatch below.
                 * The typechecker resolves a call through the innermost
                 * symbol, so a local named `release` or `free` holding a
                 * function pointer shadows the builtin of that name; when
                 * this branch sat after the name chain, codegen lowered the
                 * call as the builtin instead, printed a type error for the
                 * argument, and still emitted a binary (#2211). */
                Type* fnptr_sig = NULL;
                const char* fnptr_callee = safe_value_name(func_name);
                if (!is_var_declared(gen, func_name)) {
                    /* An actor's state field, read from its struct. */
                    ASTNode* sd = actor_state_decl(gen, func_name);
                    if (sd && is_fnptr_type(sd->node_type)) {
                        fnptr_sig = sd->node_type;
                        fnptr_callee = capture_source(gen, func_name);
                    }
                }
                if (!fnptr_sig) fnptr_sig = lookup_fnptr_local(gen, func_name);
                if (!fnptr_sig) fnptr_sig = lookup_fnptr_global(gen, func_name);   /* #2200 */
                if (fnptr_sig && fnptr_sig->kind == TYPE_FUNCTION &&
                    fnptr_sig->is_fnptr) {
                    generate_fnptr_local_call(gen, fnptr_sig, fnptr_callee, expr, ad_call_discarded);
                    break;
                }

                /* The argument temporaries of every call lowered by name
                 * (#3549): a builtin, a container store, an actor's spawn
                 * and a named function or extern alike. R3: a parameter
                 * borrows, so a fresh value given straight to one (a call's
                 * string, an interpolation, an ask's reply, a closure
                 * literal, a buffer made for the call) is held in a
                 * temporary, journaled while the call runs and released
                 * once it returns; one the callee takes over (a free, a
                 * keep, a container's adopted value) moves in instead
                 * (arg_drain_select, call_arg_borrowed). The temporaries
                 * are bound before the lowering below runs, so whichever
                 * branch writes the call reads them by name; a call
                 * through a closure value (`call`) picks its own, from the
                 * closure's parameters. The wrap holds the call's value in
                 * a temporary of its type: the type checker's, or, for an
                 * unannotated callee, the C type its definition is emitted
                 * with (#2519); with neither it drains only a call whose
                 * value is discarded. */
                ArgDrainWrap nad;
                memset(&nad, 0, sizeof(nad));
                nad.have_value = expr->node_type &&
                                 expr->node_type->kind != TYPE_VOID &&
                                 expr->node_type->kind != TYPE_UNKNOWN;
                nad.ret_ct = NULL;
                nad.ret_type = expr->node_type;
                nad.discarded = ad_call_discarded;
                int nad_is_void = (expr->node_type && expr->node_type->kind == TYPE_VOID) ||
                                  ad_call_discarded;
                if (!nad.have_value && !nad_is_void) {
                    const char* rct = NULL;
                    int shape = callee_result_shape(gen, func_name, &rct);
                    if (shape > 0) {
                        nad.have_value = 1;
                        nad.ret_ct = rct;
                    } else if (shape == 0) {
                        nad_is_void = 1;
                    }
                }
                if (strcmp(func_name, "call") != 0) {
                    arg_drain_select(gen, expr, 0, func_name, NULL, nad_is_void, &nad,
                                     call_is_builtin(gen, expr) ? ARG_SEL_BUILTIN : ARG_SEL_CALL);
                    arg_drain_open(gen, expr, &nad);
                }

                /* Slice ownership (slice_own.c puts these in the tree):
                 * take moves a slice out of a place and leaves it empty,
                 * lend marks a copy of one some other place owns, drop
                 * releases what an owning place holds, set is a store
                 * into an owning place (what it held is dropped), push
                 * grows the slice a place holds. */
                if (strncmp(func_name, "__slice_", 8) == 0 && emit_slice_own_intrinsic(gen, expr)) {
                }
                else if (strcmp(func_name, "__slice_readonly") == 0 && expr->child_count == 1) {
                    /* #3025: the intrinsic std.string's bytes() marks its
                     * view with: the same slice, read-only. */
                    fprintf(gen->output, "aether_slice_readonly(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "__slice_readonly") == 0 && expr->child_count == 2) {
                    /* #3570: and, given the string it views, a view that
                     * holds that string (a counted one). */
                    fprintf(gen->output, "aether_string_view(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", (const void*)(");
                    generate_expression(gen, expr->children[1]);
                    fprintf(gen->output, "))");
                }
                else if (strcmp(func_name, "make") == 0 && expr->node_type && expr->node_type->kind == TYPE_ARRAY) {
                    /* #1286: `make([]T, n)` is a bounded slice over a fresh
                     * zeroed buffer of n elements; `free(s)` releases it. */
                    fprintf(gen->output, "aether_slice_alloc((int64_t)(");
                    if (expr->child_count > 0) generate_expression(gen, expr->children[0]);
                    else fprintf(gen->output, "0");
                    fprintf(gen->output, "), sizeof(%s), %s)", get_c_type(expr->node_type->element_type),
                            own_slice_ops(gen, expr->node_type));
                }
                else if (strcmp(func_name, "append") == 0 && expr->child_count == 2 &&
                         type_is_slice(expr->node_type) && expr->node_type->element_type &&
                         type_is_slice(expr->children[0]->node_type) &&
                         !find_function_definition_by_name(gen->program, "append")) {
                    /* `append(xs, v)`: `v` taken first (it may read `xs`,
                     * whose storage the growth may move), then `xs` one
                     * element longer (aether_slice_grow1: in place, or the
                     * buffer reallocated to twice its capacity), and `v`
                     * stored into the new, zeroed last element as a store
                     * into an element takes it (#2921). The result is the
                     * slice; `xs` itself is unchanged, and invalid if the
                     * buffer moved, as after `free`. */
                    Type* et = expr->node_type->element_type;
                    const char* ect = get_c_type(et);
                    TempSeq s;
                    seq_open(gen, &s);
                    const char* v = seq_let(gen, &s, ect, "_ae_apv");
                    emit_value_take(gen, expr->children[1], et);
                    seq_next(gen, &s);
                    const char* g = seq_let(gen, &s, "AetherSlice", "_ae_apg");
                    fprintf(gen->output, "aether_slice_grow1(");
                    /* Slice ownership: the local that owned the buffer is
                     * left empty, after `v` was read (slice_own.c). */
                    if (annotation_has_marker(expr->annotation, "slice_consumes")) {
                        fprintf(gen->output, "aether_slice_take((AetherSlice*)&(");
                        generate_expression(gen, expr->children[0]);
                        fprintf(gen->output, "))");
                    } else {
                        generate_expression(gen, expr->children[0]);
                    }
                    /* #3568: whether the slice holds a reference `append`
                     * was given (moved out of its place, or a call's fresh
                     * result), which a refusal gives back. */
                    ASTNode* grown_from = expr->children[0];
                    /* A copy (`__slice_copy`, of a value that holds no
                     * reference of its own) is a reference the append was
                     * given too. */
                    int taken = annotation_has_marker(expr->annotation, "slice_consumes") ||
                                (grown_from && grown_from->type == AST_FUNCTION_CALL &&
                                 grown_from->value &&
                                 (strncmp(grown_from->value, "__slice_", 8) != 0 ||
                                  strcmp(grown_from->value, "__slice_copy") == 0));
                    fprintf(gen->output, ", sizeof(%s), %s, %d, ", ect,
                            own_slice_ops(gen, expr->node_type), taken);
                    emit_slice_diag_file(gen, expr);
                    fprintf(gen->output, ", %d)", expr->line);
                    seq_next(gen, &s);
                    fprintf(gen->output, "((%s*)%s.ptr)[%s.len - 1] = %s", ect, g, g, v);
                    /* #3568: an element store, which publishes what it
                     * stores as a store into a slice's element does. */
                    const char* pub = own_publish_call(
                        gen, et, cg_internf("((%s*)%s.ptr)[%s.len - 1]", ect, g, g));
                    if (pub) {
                        seq_next(gen, &s);
                        fprintf(gen->output, "%s", pub);
                    }
                    seq_next(gen, &s);
                    fprintf(gen->output, "%s", g);
                    seq_close(gen, &s);
                }
                else if (strcmp(func_name, "typeof") == 0) {
                    fprintf(gen->output, "aether_typeof(");
                    if (expr->child_count > 0) {
                        generate_expression(gen, expr->children[0]);
                    }
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "is_type") == 0) {
                    fprintf(gen->output, "aether_is_type(");
                    for (int i = 0; i < expr->child_count; i++) {
                        if (i > 0) fprintf(gen->output, ", ");
                        emit_c_builtin_arg(gen, expr->children[i]);
                    }
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "convert_type") == 0) {
                    fprintf(gen->output, "aether_convert_type(");
                    for (int i = 0; i < expr->child_count; i++) {
                        if (i > 0) fprintf(gen->output, ", ");
                        emit_c_builtin_arg(gen, expr->children[i]);
                    }
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "print") == 0) {
                    if (expr->child_count == 1 && expr->children[0]->type == AST_STRING_INTERP) {
                        // print("Hello ${name}!") — use printf mode for interp
                        gen->interp_as_printf = 1;
                        generate_expression(gen, expr->children[0]);
                        gen->interp_as_printf = 0;
                    } else
                    if (expr->child_count == 1 && expr->children[0]->node_type) {
                        ASTNode* arg = expr->children[0];
                        Type* arg_type = arg->node_type;

                        /* #3527: a string or a pointer by length, anything
                         * else by its kind's conversion (emit_print_scalar),
                         * a kind with none refused. */
                        if (arg_type->kind == TYPE_STRING) {
                            if (arg->type == AST_LITERAL) {
                                // String literal — never NULL, use printf directly
                                fprintf(gen->output, "printf(");
                                emit_string_literal_chars(gen, arg);
                                fprintf(gen->output, ")");
                            } else {
                                // Runtime string, could be NULL; by length (#2521)
                                fprintf(gen->output, "_aether_print_str(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            }
                        } else if (arg_type->kind == TYPE_PTR) {
                            // Runtime pointer, could be NULL; by length (#2521)
                            fprintf(gen->output, "_aether_print_str(");
                            generate_expression(gen, arg);
                            fprintf(gen->output, ")");
                        } else {
                            emit_print_scalar(gen, arg, 0);
                        }
                    } else if (expr->child_count == 1) {
                        ASTNode* a = expr->children[0];
                        if (a->type == AST_LITERAL && a->node_type && a->node_type->kind == TYPE_STRING) {
                            emit_print_literal_format(gen, a);
                        } else {
                            /* #3527: no type to write it by. */
                            print_fmt_refuse(gen, a, "print");
                            fprintf(gen->output, "(void)0");
                        }
                    } else if (expr->child_count >= 2 && expr->children[0]->type == AST_LITERAL &&
                               expr->children[0]->node_type && expr->children[0]->node_type->kind == TYPE_STRING &&
                               expr->children[0]->value) {
                        // Multi-arg with literal format string: auto-fix specifiers.
                        // Written by the runtime formatter, whose %f is '.'
                        // whatever the process locale (#3525).
                        const char* fmt = expr->children[0]->value;
                        fprintf(gen->output, "_aether_interp_print(\"");
                        int arg_idx = 1;
                        for (int fi = 0; fmt[fi]; fi++) {
                            if (fmt[fi] == '%' && fmt[fi + 1]) {
                                fi++;
                                while (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' ||
                                       fmt[fi] == '#' || fmt[fi] == '0') fi++;
                                while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++;
                                if (fmt[fi] == '.') { fi++; while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++; }
                                if (fmt[fi] == '%') {
                                    fprintf(gen->output, "%%%%");
                                } else if (arg_idx < expr->child_count) {
                                    /* #3527: the argument's own conversion. */
                                    emit_print_format_spec(gen, expr->children[arg_idx]);
                                    arg_idx++;
                                } else {
                                    fprintf(gen->output, "%%%c", fmt[fi]);
                                }
                            } else {
                                switch (fmt[fi]) {
                                    case '\n': fprintf(gen->output, "\\n"); break;
                                    case '\t': fprintf(gen->output, "\\t"); break;
                                    case '\r': fprintf(gen->output, "\\r"); break;
                                    case '\\': fprintf(gen->output, "\\\\"); break;
                                    case '"':  fprintf(gen->output, "\\\""); break;
                                    default:   fprintf(gen->output, "%c", fmt[fi]); break;
                                }
                            }
                        }
                        fprintf(gen->output, "\", ");
                        for (int i = 1; i < expr->child_count; i++) {
                            if (i > 1) fprintf(gen->output, ", ");
                            emit_print_format_arg(gen, expr->children[i]);   /* #3527 */
                        }
                        fprintf(gen->output, ")");
                    } else {
                        // Non-literal format string — use %s to prevent format injection
                        fprintf(gen->output, "printf(\"%%s\", ");
                        generate_expression(gen, expr->children[0]);
                        fprintf(gen->output, ")");
                    }
                }
                else if (strcmp(func_name, "println") == 0) {
                    // println("...${expr}..."): the interpolation is printed
                    // with its newline in the same format, so the line is
                    // one write under the stream's lock (#2521).
                    if (expr->child_count == 1 && expr->children[0]->type == AST_STRING_INTERP) {
                        gen->interp_as_printf = 2;
                        generate_expression(gen, expr->children[0]);
                        gen->interp_as_printf = 0;
                    } else
                    if (expr->child_count == 1 && expr->children[0]->node_type) {
                        ASTNode* arg = expr->children[0];
                        Type* arg_type = arg->node_type;
                        /* #3527: a string or a pointer by length, anything
                         * else by its kind's conversion (emit_print_scalar),
                         * a long double included, which fell through to
                         * `%d`; a kind with none refused. */
                        if (arg_type->kind == TYPE_STRING) {
                            if (arg->type == AST_LITERAL && arg->value_len > 0) {
                                /* Every byte, NULs included (#2520), and
                                 * the newline in the same write (#2521). */
                                emit_string_literal_write(gen, arg, 1);
                            } else if (arg->type == AST_LITERAL) {
                                // String literal — never NULL, use puts() directly
                                fprintf(gen->output, "puts(");
                                emit_string_literal_chars(gen, arg);
                                fprintf(gen->output, ")");
                            } else {
                                /* Runtime string, could be NULL; by length
                                 * (#2521). A fresh one is the call's
                                 * argument temporary, released once it is
                                 * written (#3549). */
                                fprintf(gen->output, "_aether_println_str(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            }
                        } else if (arg_type->kind == TYPE_PTR) {
                            // Runtime pointer, could be NULL; by length (#2521)
                            fprintf(gen->output, "_aether_println_str(");
                            generate_expression(gen, arg);
                            fprintf(gen->output, ")");
                        } else {
                            emit_print_scalar(gen, arg, 1);
                        }
                    } else if (expr->child_count == 1) {
                        ASTNode* a = expr->children[0];
                        if (a->type == AST_LITERAL && a->node_type && a->node_type->kind == TYPE_STRING) {
                            // println("text") → puts("text") which adds \n automatically
                            fprintf(gen->output, "puts(");
                            emit_string_literal_chars(gen, a);
                            fprintf(gen->output, ")");
                        } else {
                            /* #3527: no type to write it by. */
                            print_fmt_refuse(gen, a, "println");
                            fprintf(gen->output, "(void)0");
                        }
                    } else if (expr->child_count == 0) {
                        fprintf(gen->output, "putchar('\\n')");
                    } else if (expr->child_count >= 2 && expr->children[0]->type == AST_LITERAL &&
                               expr->children[0]->node_type && expr->children[0]->node_type->kind == TYPE_STRING &&
                               expr->children[0]->value) {
                        // Multi-arg with literal format: auto-fix specifiers + newline,
                        // by the runtime formatter, as print's above (#3525).
                        const char* fmt = expr->children[0]->value;
                        fprintf(gen->output, "_aether_interp_print(\"");
                        int arg_idx = 1;
                        for (int fi = 0; fmt[fi]; fi++) {
                            if (fmt[fi] == '%' && fmt[fi + 1]) {
                                fi++;
                                while (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' ||
                                       fmt[fi] == '#' || fmt[fi] == '0') fi++;
                                while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++;
                                if (fmt[fi] == '.') { fi++; while (fmt[fi] >= '0' && fmt[fi] <= '9') fi++; }
                                if (fmt[fi] == '%') {
                                    fprintf(gen->output, "%%%%");
                                } else if (arg_idx < expr->child_count) {
                                    /* #3527: the argument's own conversion. */
                                    emit_print_format_spec(gen, expr->children[arg_idx]);
                                    arg_idx++;
                                } else {
                                    fprintf(gen->output, "%%%c", fmt[fi]);
                                }
                            } else {
                                switch (fmt[fi]) {
                                    case '\n': fprintf(gen->output, "\\n"); break;
                                    case '\t': fprintf(gen->output, "\\t"); break;
                                    case '\r': fprintf(gen->output, "\\r"); break;
                                    case '\\': fprintf(gen->output, "\\\\"); break;
                                    case '"':  fprintf(gen->output, "\\\""); break;
                                    default:   fprintf(gen->output, "%c", fmt[fi]); break;
                                }
                            }
                        }
                        fprintf(gen->output, "\\n\", ");
                        for (int i = 1; i < expr->child_count; i++) {
                            if (i > 1) fprintf(gen->output, ", ");
                            emit_print_format_arg(gen, expr->children[i]);   /* #3527 */
                        }
                        fprintf(gen->output, ")");
                    } else {
                        // Non-literal format string — use %s to prevent format injection
                        fprintf(gen->output, "printf(\"%%s\\n\", ");
                        generate_expression(gen, expr->children[0]);
                        fprintf(gen->output, ")");
                    }
                }
                else if (strcmp(func_name, "wait_for_idle") == 0) {
                    fprintf(gen->output, "scheduler_wait()");
                }
                else if (strcmp(func_name, "sleep") == 0 && expr->child_count == 1) {
                    // Route through the runtime's aether_sleep_ms wrapper —
                    // a stable, prefixed symbol that won't collide with
                    // libc's sleep() if user code declares `extern sleep`
                    // for an unrelated binding. See issue #233.
                    fprintf(gen->output, "aether_sleep_ms(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "getenv") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "getenv(");
                    emit_string_as_c_chars(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                /* #1993: the builtin only claims this name while the program
                   has not defined one of its own. `atoi` is an ordinary
                   identifier, and a program that defines it had the definition
                   emitted (mangled, since atoi is a reserved libc name) while
                   every CALL still went to the builtin, so the function was
                   dead code and the call carried libc's signature. A program's
                   own function wins, which is the same rule #1967 settled for
                   types. */
                else if (strcmp(func_name, "atoi") == 0 && expr->child_count == 1 &&
                         !find_function_definition_by_name(gen->program, "atoi")) {
                    fprintf(gen->output, "atoi(");
                    emit_string_as_c_chars(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "exit") == 0) {
                    fprintf(gen->output, "exit(");
                    if (expr->child_count == 1) {
                        generate_expression(gen, expr->children[0]);
                    } else {
                        fprintf(gen->output, "0");
                    }
                    fprintf(gen->output, ")");
                }
                /* A string is released as `release` releases it (below): the
                 * place it is read from owns a counted string (R2). */
                else if (strcmp(func_name, "free") == 0 && expr->child_count == 1 &&
                         type_is_slice(expr->children[0]->node_type)) {
                    /* #3072, #3568: `free` of a place gives back the
                     * reference it holds (aether_slice_free), the buffer
                     * and what its elements hold going with the last; the
                     * element type's drop comes from the buffer. A view no
                     * place holds (`free(xs[1..])`) holds no reference, and
                     * is refused by name (aether_slice_free_view). */
                    ASTNode* sl = expr->children[0];
                    int view = sl->type == AST_SLICE_EXPR || sl->type == AST_SLICE_FROM_ARRAY ||
                               annotation_has_marker(expr->annotation, "slice_free_view");
                    fprintf(gen->output, view ? "aether_slice_free_view(" : "aether_slice_free(");
                    generate_expression(gen, sl);
                    fprintf(gen->output, ", ");
                    emit_slice_diag_file(gen, expr);
                    fprintf(gen->output, ", %d)", expr->line);
                }
                else if (strcmp(func_name, "free") == 0 && expr->child_count == 1 &&
                         !(expr->children[0]->node_type &&
                           expr->children[0]->node_type->kind == TYPE_STRING)) {
                    fprintf(gen->output, "free((void*)");
                    generate_expression_as_elem_ptr(gen, expr->children[0]);   /* #1286 */
                    fprintf(gen->output, ")");
                }
                // release(X) — explicit release sugar for heap strings,
                // for `defer release(body)` after `body, err =
                // http.get(url)` without reaching for std.string.
                //
                // Lowerings, chosen by what the codegen knows about
                // the argument:
                //
                //  1. A string local (is_heap_string_var) releases its
                //     reference and is left empty, so its scope exit
                //     releases nothing.
                //
                //  2. A field read or an element releases that place's
                //     reference.
                //
                //  3. A literal / borrowed param / any other expression
                //     falls back to string_release, which is
                //     literal-safe (no-ops unless the value carries the
                //     AetherString magic header).
                else if ((strcmp(func_name, "isolate") == 0 ||
                          strcmp(func_name, "consume") == 0) &&
                         expr->child_count == 1) {
                    /* #479 Isolated[T] is a compile-time-only, move-only
                     * wrapper. isolate() and consume() are both the identity at
                     * runtime (TYPE_ISOLATED lowers to the wrapped type's C
                     * type, see get_c_type), so emit the argument unchanged with
                     * zero runtime cost. The move-only linearity guarantee is
                     * enforced entirely in the type checker's move pass. */
                    generate_expression(gen, expr->children[0]);
                }
                else if (expr->child_count == 1 && consuming_free_symbol(gen, func_name_norm) &&
                         expr->children[0]->type == AST_IDENTIFIER && expr->children[0]->value &&
                         !is_var_declared(gen, expr->children[0]->value) &&
                         is_module_global_var(gen, expr->children[0]->value) &&
                         expr->children[0]->node_type &&
                         expr->children[0]->node_type->kind == TYPE_STRING) {
                    /* R3: a module `var` owns its string as a local does:
                     * freed, it gives its reference back and is left empty,
                     * so the next store finds nothing to release. A `string`
                     * var's empty value is stored as any other is, under its
                     * lock (#3522); a `ptr` var holding a string has none. */
                    const char* g = expr->children[0]->value;
                    if (is_module_string_var(gen, g)) {
                        fprintf(gen->output, "(");
                        emit_module_string_store(gen, g, NULL, NULL);
                        fprintf(gen->output, ", (void)0)");
                    } else {
                        fprintf(gen->output, "(aether_heap_str_free((void*)%s), %s = NULL, (void)0)",
                                g, g);
                    }
                }
                else if ((strcmp(func_name, "release") == 0 || strcmp(func_name, "free") == 0) &&
                         expr->child_count == 1) {
                    ASTNode* arg = expr->children[0];
                    if (arg->node_type && arg->node_type->kind == TYPE_STRING) {
                        if (arg->type == AST_IDENTIFIER && arg->value &&
                            is_heap_string_var(gen, arg->value)) {
                            /* A string local owns what it holds (R2): its
                             * reference is released and it is left empty. */
                            fprintf(gen->output, "(aether_heap_str_free((void*)%s), %s = NULL, (void)0)",
                                    arg->value, arg->value);
                        } else if (field_read_can_hand_off(arg)) {
                            emit_string_field_free(gen, arg);
                        } else if (string_element_free_kind(gen, arg)) {
                            emit_string_element_free(gen, arg);   /* #2618 */
                        } else {
                            fprintf(gen->output, "string_release(");
                            generate_expression(gen, arg);
                            fprintf(gen->output, ")");
                        }
                    } else {
                        /* A reported error, not a bare stderr line: the
                         * driver bails when codegen raised the error count,
                         * so the build exits non-zero instead of handing a
                         * binary that skips the release to the user
                         * (#2211). */
                        aether_error_full(
                            "release(): only `string` is supported today",
                            expr->line, expr->column,
                            "for other heap types call the typed release "
                            "function: *StringSeq -> string.string_seq_free, "
                            "*Map -> hashmap.free",
                            "in release() call", AETHER_ERR_TYPE_MISMATCH);
                        fprintf(gen->output, "0 /* release() type error */");
                    }
                }
                // string.release(X) — the namespaced sibling of the bare
                // release() builtin (resolves to the string_release
                // extern). When X is a string local, it is lowered as
                // release() lowers one, so it is released once and its
                // scope exit releases nothing. Other arguments (literals,
                // borrowed params) fall through to the plain,
                // literal-safe string_release call.
                else if ((strcmp(func_name, "string_release") == 0 ||
                          strcmp(func_name, "string.release") == 0 ||
                          cfree_sym_is(gen, func_name_norm, "string_release")) &&
                         expr->child_count == 1 &&
                         expr->children[0]->type == AST_IDENTIFIER &&
                         expr->children[0]->value &&
                         is_heap_string_var(gen, expr->children[0]->value)) {
                    /* A string local: its reference released, the local
                     * left empty, so its scope exit releases nothing. */
                    ASTNode* arg = expr->children[0];
                    fprintf(gen->output, "(aether_heap_str_free((void*)%s), %s = NULL, (void)0)",
                            arg->value, arg->value);
                }
                // string.free(X) on a string local: as string.release(X).
                else if ((strcmp(func_name, "string_free") == 0 ||
                          strcmp(func_name, "string.free") == 0 ||
                          cfree_sym_is(gen, func_name_norm, "string_free")) &&
                         expr->child_count == 1 &&
                         expr->children[0]->type == AST_IDENTIFIER &&
                         expr->children[0]->value &&
                         is_heap_string_var(gen, expr->children[0]->value)) {
                    ASTNode* arg = expr->children[0];
                    fprintf(gen->output, "(aether_heap_str_free((void*)%s), %s = NULL, (void)0)",
                            arg->value, arg->value);
                }
                // The same for a struct's string field, which owns its value
                // as a tracked local does: freed here, it must not be freed
                // again by the next store into the field or by the struct's
                // destructor (emit_string_field_free).
                else if ((cfree_sym_is(gen, func_name_norm, "string_free") ||
                          cfree_sym_is(gen, func_name_norm, "string_release")) &&
                         expr->child_count == 1 &&
                         field_read_can_hand_off(expr->children[0])) {
                    emit_string_field_free(gen, expr->children[0]);
                }
                // #2618: and for an element of an array that owns its
                // elements, which the array would free again.
                else if ((cfree_sym_is(gen, func_name_norm, "string_free") ||
                          cfree_sym_is(gen, func_name_norm, "string_release")) &&
                         expr->child_count == 1 &&
                         string_element_free_kind(gen, expr->children[0])) {
                    emit_string_element_free(gen, expr->children[0]);
                }
                // string.seq_free(seq) on a place (a local, a field, an
                // element) releases what the place holds and leaves it
                // empty, so the place's own release finds nothing (R2).
                else if ((strcmp(func_name_norm, "string_seq_free") == 0 ||
                          strcmp(func_name, "string_seq_free") == 0) &&
                         expr->child_count == 1) {
                    ASTNode* arg = expr->children[0];
                    if (arg->type == AST_IDENTIFIER || arg->type == AST_MEMBER_ACCESS ||
                        arg->type == AST_ARRAY_ACCESS) {
                        fprintf(gen->output, "_aether_seq_free_place((StringSeq**)&(");
                        generate_expression(gen, arg);
                        fprintf(gen->output, "))");
                    } else {
                        fprintf(gen->output, "string_seq_free(");
                        generate_expression(gen, arg);
                        fprintf(gen->output, ")");
                    }
                }
                // ref(value) — create a heap-allocated mutable cell
                else if (strcmp(func_name, "ref") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "\n#if AETHER_GCC_COMPAT\n");
                    fprintf(gen->output, "({ intptr_t* _ae_r = (intptr_t*)_aether_alloc(sizeof(intptr_t), 0, \"out of memory allocating a ref\"); *_ae_r = (intptr_t)(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, "); (void*)_ae_r; })");
                    fprintf(gen->output, "\n#else\n");
                    fprintf(gen->output, "_aether_ref_new((intptr_t)(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, "))");
                    fprintf(gen->output, "\n#endif\n");
                }
                // ref_get(r) — read from a ref cell
                else if (strcmp(func_name, "ref_get") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "(*(intptr_t*)");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // ref_set(r, value) — write to a ref cell
                else if (strcmp(func_name, "ref_set") == 0 && expr->child_count == 2) {
                    fprintf(gen->output, "(*(intptr_t*)");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, " = (intptr_t)(");
                    generate_expression(gen, expr->children[1]);
                    fprintf(gen->output, "))");
                }
                // ref_free(r) — free a ref cell
                else if (strcmp(func_name, "ref_free") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "free(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // lazy(closure) — create a thunk (deferred computation)
                else if (strcmp(func_name, "lazy") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "_aether_thunk_new(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // force(thunk) — evaluate if needed, return cached value
                // Returns intptr_t — the assignment context determines the C type
                else if (strcmp(func_name, "force") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "_aether_thunk_force(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // thunk_free(t) — free a thunk and its closure environment
                else if (strcmp(func_name, "thunk_free") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "_aether_thunk_free(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "clock_ns") == 0 && expr->child_count == 0) {
                    // Always call the helper. The previous `#if AETHER_GCC_COMPAT`
                    // split inlined a statement-expression on GCC/Clang; that
                    // emitted preprocessor directives in the middle of an
                    // expression, which is fragile (any surrounding context that
                    // doesn't put the `#` at column 0 — e.g. macro expansion or
                    // a stale include order — collapses to an empty RHS and a
                    // spurious `undeclared identifier` on the lhs). The helper
                    // has the same per-platform `clock_gettime` / Windows /
                    // freestanding variants; modern compilers inline it anyway.
                    fprintf(gen->output, "_aether_clock_ns()");
                }
                else if (strcmp(func_name, "print_char") == 0 && expr->child_count >= 1) {
                    fprintf(gen->output, "putchar(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // select(linux: val, windows: val, macos: val, default: val)
                // Compile-time platform selection via #ifdef chain
                else if (strcmp(func_name, "select") == 0 && expr->child_count >= 1) {
                    // Find the matching platform and default
                    ASTNode* linux_val = NULL;
                    ASTNode* windows_val = NULL;
                    ASTNode* macos_val = NULL;
                    ASTNode* default_val = NULL;
                    /* A key that is not a platform is a build symbol
                     * (#1527). Those are known now, so a matching one wins
                     * outright and the value is emitted with no directive:
                     * the platform chain only decides what a build symbol did
                     * not already answer. First match wins, left to right. */
                    ASTNode* defined_val = NULL;
                    for (int i = 0; i < expr->child_count; i++) {
                        ASTNode* arg = expr->children[i];
                        if (arg && arg->type == AST_NAMED_ARG && arg->value) {
                            if (strcmp(arg->value, "linux") == 0)
                                linux_val = arg->children[0];
                            else if (strcmp(arg->value, "windows") == 0)
                                windows_val = arg->children[0];
                            else if (strcmp(arg->value, "macos") == 0)
                                macos_val = arg->children[0];
                            else if (strcmp(arg->value, "other") == 0)
                                default_val = arg->children[0];
                            else if (!defined_val && aether_define_is_set(arg->value))
                                defined_val = arg->children[0];
                        }
                    }
                    if (defined_val) {
                        generate_expression(gen, defined_val);
                        goto by_name_done;
                    }
                    /* A platform with no value and no `other:` is E0701 in
                     * the typechecker (#3002, check_select_platforms), so
                     * each `#error` below is reached only by a tree it did
                     * not check. */
                    // Emit #ifdef chain
                    fprintf(gen->output, "\n#ifdef _WIN32\n");
                    if (windows_val) {
                        generate_expression(gen, windows_val);
                    } else if (default_val) {
                        generate_expression(gen, default_val);
                    } else {
                        fprintf(gen->output, "#error \"select() has no value for windows and no other: fallback\"");
                    }
                    fprintf(gen->output, "\n#elif defined(__APPLE__)\n");
                    if (macos_val) {
                        generate_expression(gen, macos_val);
                    } else if (default_val) {
                        generate_expression(gen, default_val);
                    } else {
                        fprintf(gen->output, "#error \"select() has no value for macos and no other: fallback\"");
                    }
                    fprintf(gen->output, "\n#else\n");
                    if (linux_val) {
                        generate_expression(gen, linux_val);
                    } else if (default_val) {
                        generate_expression(gen, default_val);
                    } else {
                        fprintf(gen->output, "#error \"select() has no value for linux and no other: fallback\"");
                    }
                    fprintf(gen->output, "\n#endif\n");
                }
                // each(array, count, closure) — iterate array calling closure for each element
                // Usage: each(items, count) |item| { ... }
                // The trailing block becomes the last child (a closure)
                // box_closure(closure) — heap-allocate a closure so it can be stored in a list
                else if (strcmp(func_name, "box_closure") == 0 && expr->child_count == 1) {
                    /* A bare function has no environment, so it is not an
                     * _AeClosure and C rejected it outright. Wrap it in the
                     * same env-ignoring adapter a ptr-typed struct field
                     * assignment uses, so the one operation that exists to
                     * make a value safe for unbox_closure accepts the value
                     * most likely to need it. */
                    if (bare_top_level_fn(gen, expr->children[0])) {
                        const char* bn = expr->children[0]->value;
                        register_bare_fn_adapter(gen, bn);
                        fprintf(gen->output,
                                "_aether_box_closure((_AeClosure){ .fn = (void(*)(void))_aether_bare_adapter_%s, .env = NULL })",
                                bn);
                    } else {
                        /* The box holds a reference of its own. */
                        fprintf(gen->output, "_aether_box_closure(");
                        emit_closure_take(gen, expr->children[0]);
                        fprintf(gen->output, ")");
                    }
                }
                else if (strcmp(func_name, "release_closure") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "_aether_release_closure(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // unbox_closure(ptr) — retrieve a closure from a heap pointer
                else if (strcmp(func_name, "unbox_closure") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "_aether_unbox_closure_owned(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                // read_char() — read a single character from stdin (blocking)
                else if (strcmp(func_name, "read_char") == 0 && expr->child_count == 0) {
                    fprintf(gen->output, "getchar()");
                }
                // char_at(str, index) — ASCII value of character at position.
                // Route through the magic-aware string_char_at: the operand
                // may now be a magic AetherString (string ops return magic),
                // so a raw `(const char*)expr[idx]` would index into the
                // struct header instead of the payload.
                else if (strcmp(func_name, "char_at") == 0 && expr->child_count >= 1) {
                    fprintf(gen->output, "((int)string_char_at(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", ");
                    if (expr->child_count >= 2) {
                        generate_expression(gen, expr->children[1]);
                    } else {
                        fprintf(gen->output, "0");
                    }
                    fprintf(gen->output, "))");
                }
                // str_eq(a, b) — string equality (returns 1 or 0). Route
                // through magic-aware string_equals: operands may be magic
                // AetherStrings; raw strcmp would compare header bytes.
                else if (strcmp(func_name, "str_eq") == 0 && expr->child_count == 2) {
                    fprintf(gen->output, "string_equals(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", ");
                    generate_expression(gen, expr->children[1]);
                    fprintf(gen->output, ")");
                }
                // raw_mode() / cooked_mode() — terminal mode control
                else if (strcmp(func_name, "raw_mode") == 0 && expr->child_count == 0) {
                    fprintf(gen->output, "_aether_raw_mode()");
                }
                else if (strcmp(func_name, "cooked_mode") == 0 && expr->child_count == 0) {
                    fprintf(gen->output, "_aether_cooked_mode()");
                }
                // builder_context() — returns the current builder context from the stack
                else if (strcmp(func_name, "builder_context") == 0) {
                    fprintf(gen->output, "_aether_ctx_get()");
                }
                // spawn_sandboxed(grants, program, arg) — launch sandboxed child process
                else if (strcmp(func_name, "spawn_sandboxed") == 0 && expr->child_count >= 2) {
                    fprintf(gen->output, "aether_spawn_sandboxed(");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ", ");
                    emit_c_builtin_arg(gen, expr->children[1]);
                    if (expr->child_count >= 3) {
                        fprintf(gen->output, ", ");
                        emit_c_builtin_arg(gen, expr->children[2]);
                    } else {
                        fprintf(gen->output, ", NULL");
                    }
                    fprintf(gen->output, ")");
                }
                // sandbox_push(grants) / sandbox_pop(): a grant level on this
                // thread, kept by the runtime (#2955)
                else if (strcmp(func_name, "sandbox_push") == 0 && expr->child_count == 1) {
                    fprintf(gen->output, "aether_sandbox_push((void*)(intptr_t)");
                    generate_expression(gen, expr->children[0]);
                    fprintf(gen->output, ")");
                }
                else if (strcmp(func_name, "sandbox_pop") == 0 && expr->child_count == 0) {
                    fprintf(gen->output, "aether_sandbox_pop()");
                }
                // sandbox_install() / sandbox_uninstall(): nothing to do
                // since #2955. The check reads the thread's levels, so a push
                // is all it takes; the process-wide checker these set and
                // cleared is gone. Kept so code that calls them still builds.
                else if ((strcmp(func_name, "sandbox_install") == 0 ||
                          strcmp(func_name, "sandbox_uninstall") == 0) && expr->child_count == 0) {
                    fprintf(gen->output, "((void)0)");
                }
                // builder_depth() — returns the current builder nesting depth
                else if (strcmp(func_name, "builder_depth") == 0) {
                    fprintf(gen->output, "_aether_ctx_depth");
                }
                else if (strcmp(func_name, "call") == 0 && expr->child_count >= 1 &&
                         is_fnptr_type(expr->children[0]->node_type)) {
                    generate_fnptr_value_call(gen, expr, ad_call_discarded);
                }
                // call(closure_var, args...) — invoke a closure stored in a variable
                // Looks up the closure's hoisted function signature and calls through it
                else if (strcmp(func_name, "call") == 0 && expr->child_count >= 1) {
                    ASTNode* closure_arg = expr->children[0];
                    // Look up the closure ID from the variable name. An entry
                    // with closure_id == -1 means the variable was reassigned
                    // to a different closure and has no single static identity;
                    // treat it the same as "not found" and fall back to generic
                    // function-pointer dispatch.
                    // A closure variable that is ALSO a Route 1 promoted name
                    // is reassignable by construction (some closure writes it)
                    // and must go through the generic path too.
                    int found_id = -1;
                    if (closure_arg && closure_arg->type == AST_IDENTIFIER && closure_arg->value &&
                        !is_promoted_capture(gen, closure_arg->value)) {
                        /* #2513: the variable of this scope, not any of the name. */
                        found_id = closure_var_id(gen, gen->closure_var_scope, closure_arg->value);
                    }

                    if (found_id >= 0) {
                        /* #2493: a heap-string argument the closure's
                         * parameter does not keep is freed after the call,
                         * by the wrap a named call gets. The literal's
                         * body decides, as a function's does; the wrap
                         * yields what the closure's C function returns. */
                        ArgDrainWrap ad;
                        ad.have_value = 0;
                        ad.ret_ct = NULL;
                        ad.ret_type = NULL;
                        ad.discarded = ad_call_discarded;
                        ASTNode* literal = NULL;
                        for (int cj = 0; cj < gen->closure_count; cj++) {
                            if (gen->closures[cj].id != found_id) continue;
                            literal = gen->closures[cj].closure_node;
                            ad.ret_ct = resolve_closure_return_type(gen, cj);
                            ad.have_value = strcmp(ad.ret_ct, "void") != 0;
                            break;
                        }
                        arg_drain_select(gen, expr, 1, NULL, literal,
                                         !ad.have_value || ad_call_discarded, &ad, ARG_SEL_CALL);
                        arg_drain_open(gen, expr, &ad);
                        // Generate typed call: _closure_fn_N((_closure_env_N*)closure.env, args...)
                        fprintf(gen->output, "_closure_fn_%d((_closure_env_%d*)",
                                found_id, found_id);
                        generate_expression(gen, closure_arg);
                        fprintf(gen->output, ".env");
                        int lit_pi = 0;   /* the literal's parameter the argument binds */
                        for (int i = 1; i < expr->child_count; i++) {
                            ASTNode* arg = expr->children[i];
                            // Skip trailing-DSL-block closures (handled via
                            // _ctx injection, not passed as args). Regular
                            // closure-literal args are real arguments and
                            // must be forwarded.
                            if (arg && arg->type == AST_CLOSURE &&
                                arg->value && strcmp(arg->value, "trailing") == 0) continue;
                            fprintf(gen->output, ", ");
                            Type* lit_pt = NULL;
                            for (int pj = 0, seen = 0; literal && pj < literal->child_count; pj++) {
                                ASTNode* p = literal->children[pj];
                                if (!p || p->type != AST_CLOSURE_PARAM) continue;
                                if (seen++ == lit_pi) { lit_pt = p->node_type; break; }
                            }
                            lit_pi++;
                            emit_value_call_argument(gen, arg, lit_pt,
                                                     literal ? literal->node_type : NULL, lit_pi - 1);
                        }
                        fprintf(gen->output, ")");
                        arg_drain_close(gen, expr, &ad);
                    } else {
                        /* Fallback: generic closure invocation via
                         * function-pointer cast.  Determine the
                         * cast's return type from (in order):
                         *
                         *   1. the call expression's node_type (the
                         *      typechecker fills this in when the
                         *      `fn`-typed variable has a known
                         *      return-type signature).
                         *   2. the closure_arg's declared
                         *      `return_type` (when `cb` has a typed
                         *      `fn(args) -> ret` signature).
                         *   3. the **enclosing function's** declared
                         *      return type — handles the bare-`fn`
                         *      shape `f(cb: fn) -> R { return cb(...) }`
                         *      that has no signature info to read.
                         *
                         * Pre-fix: when all three were UNKNOWN the
                         * cast defaulted to `int`.  For non-int
                         * returns this was a silent miscompile —
                         * float, string, ptr all wrong:
                         *   - float: int return slot reads rax instead
                         *     of xmm0 (x86-64 SysV) → silent zero.
                         *   - string: int reinterpreted as
                         *     AetherString* → segfault when the
                         *     heap-tracker dereferences it.
                         *   - ptr: UB but happens to survive on
                         *     x86-64 SysV (int and ptr both in rax);
                         *     gcc warns "returning 'int' from a
                         *     function with return type 'const
                         *     char *'", and on Windows LLP64 the
                         *     upper 32 bits truncate.
                         * Filed in aether/fn_return_float_cast.md
                         * (widened to "any non-int return") from
                         * the AeVG (CVG → Aether) port.
                         *
                         * The arg-type slots get the same
                         * closure_arg-declared-signature path when
                         * available, falling back to the supplied
                         * arg's `node_type`. */
                        Type* closure_sig = (closure_arg && closure_arg->node_type &&
                                             closure_arg->node_type->kind == TYPE_FUNCTION)
                                            ? closure_arg->node_type : NULL;
                        /* The result slot is what the typechecker stamped:
                         * the callee's signature, or the binding / return
                         * type that annotates an erased call (#2054). With
                         * nothing stamped the result is int, the language's
                         * default for an erased call, and the checker has
                         * said so where it matters. The enclosing function's
                         * return type is not consulted: a call compared or
                         * combined inside a function returning a struct is
                         * not returning that struct. */
                        Type* ret_t = NULL;
                        if (expr->node_type && expr->node_type->kind != TYPE_VOID &&
                            expr->node_type->kind != TYPE_UNKNOWN) {
                            ret_t = expr->node_type;
                        } else if (closure_sig && closure_sig->return_type &&
                                   closure_sig->return_type->kind != TYPE_UNKNOWN) {
                            ret_t = closure_sig->return_type;
                        }
                        const char* ret = ret_t ? get_c_type(ret_t) : "int";
                        /* #2499: no literal to read, so an owned string
                         * argument is freed after the call only under
                         * the program-wide closure-argument convention
                         * (arg_drain_verdict). */
                        ArgDrainWrap ad;
                        ad.ret_ct = ret;
                        ad.ret_type = NULL;
                        ad.have_value = strcmp(ret, "void") != 0;
                        ad.discarded = ad_call_discarded;
                        arg_drain_select(gen, expr, 1, NULL, NULL,
                                         !ad.have_value || ad_call_discarded, &ad, ARG_SEL_CALL);
                        /* #2519: an owned closure used as the callee (a
                         * literal, or one a call hands over: `call(
                         * make_counter())`) is held by nothing else. It
                         * is hoisted into the wrap's temp, which the two
                         * reads below (`.fn`, `.env`) name instead of
                         * evaluating the callee twice, and released after
                         * the call. */
                        arg_drain_room(&ad);
                        if (closure_arg && !arg_drain_lookup(closure_arg) &&
                            ((closure_arg->type == AST_CLOSURE &&
                              !(closure_arg->value && strcmp(closure_arg->value, "trailing") == 0)) ||
                             call_returns_owned_closure(gen, closure_arg))) {
                            ad.closure[ad.count] = 1;
                            ad.idx[ad.count++] = 0;
                        } else if (closure_arg && !arg_drain_lookup(closure_arg) &&
                                   (is_closure_cell_read(gen, closure_arg) ||
                                    !closure_callee_is_path(closure_arg))) {
                            /* #2755: a closure a cell holds is held for its
                             * own call, which may rebind the cell and give
                             * back the cell's reference to it. #3099: so is
                             * any callee other than a name or a field path
                             * (`fs[pick()]`), which is also read twice below
                             * (`.fn`, `.env`): held once, it is evaluated
                             * once. */
                            ad.closure[ad.count] = 2;
                            ad.idx[ad.count++] = 0;
                        }
                        /* #2847: with no parameter types to coerce to, the
                         * closures this call reaches only coerced are
                         * called through their own. */
                        int erased = !closure_sig || closure_sig->param_count == 0;
                        /* A result nobody reads is cast to void in each
                         * branch below, so the wrap must not store it. */
                        if (erased && ad_call_discarded) ad.have_value = 0;
                        arg_drain_open(gen, expr, &ad);
                        int as_void = !ad.have_value || ad_call_discarded;
                        int dispatched = erased ? emit_erased_call_dispatch(gen, expr, closure_arg,
                                                                            ret, as_void) : 0;
                        if (dispatched && as_void) fprintf(gen->output, "(void)");
                        fprintf(gen->output, "((%s(*)(void*", ret);
                        int sig_pi = 0;
                        for (int i = 1; i < expr->child_count; i++) {
                            ASTNode* arg = expr->children[i];
                            if (arg && arg->type == AST_CLOSURE &&
                                arg->value && strcmp(arg->value, "trailing") == 0) continue;
                            const char* atype = "int";
                            if (closure_sig && sig_pi < closure_sig->param_count &&
                                closure_sig->param_types &&
                                closure_sig->param_types[sig_pi] &&
                                closure_sig->param_types[sig_pi]->kind != TYPE_UNKNOWN) {
                                atype = get_c_type(closure_sig->param_types[sig_pi]);
                            } else if (arg && arg->node_type) {
                                atype = get_c_type(arg->node_type);
                            } else if (arg && arg->type == AST_CLOSURE) {
                                atype = "_AeClosure";
                            }
                            fprintf(gen->output, ", %s", atype);
                            sig_pi++;
                        }
                        /* #3091: through `_aether_callee_fn`, which
                         * panics at this call when the closure is empty. */
                        fprintf(gen->output, "))_aether_callee_fn(");
                        generate_expression(gen, closure_arg);
                        fprintf(gen->output, ".fn, \"empty_closure_call: call through an empty closure at \" ");
                        emit_slice_diag_file(gen, expr);
                        fprintf(gen->output, " \":%d:%d\"))(", expr->line, expr->column);
                        generate_expression(gen, closure_arg);
                        fprintf(gen->output, ".env");
                        int arg_pi = 0;
                        for (int i = 1; i < expr->child_count; i++) {
                            ASTNode* arg = expr->children[i];
                            if (arg && arg->type == AST_CLOSURE &&
                                arg->value && strcmp(arg->value, "trailing") == 0) continue;
                            fprintf(gen->output, ", ");
                            /* #2723: the parameter the cast above declares:
                             * the signature's, else the argument's own. */
                            Type* sig_pt = (closure_sig && arg_pi < closure_sig->param_count &&
                                            closure_sig->param_types &&
                                            closure_sig->param_types[arg_pi] &&
                                            closure_sig->param_types[arg_pi]->kind != TYPE_UNKNOWN)
                                           ? closure_sig->param_types[arg_pi] : NULL;
                            arg_pi++;
                            /* Coerced only into a parameter type the signature
                             * gives: with none, the argument's own type is no
                             * slot to wrap it for (an erased `fn`, #2840). */
                            if (sig_pt) emit_value_call_argument(gen, arg, sig_pt, closure_sig, arg_pi - 1);
                            else if (!arg || !array_literal_arg_temp(gen, arg))
                                generate_sized_array_argument(gen, arg, arg ? arg->node_type : NULL);
                        }
                        fprintf(gen->output, ")");
                        for (int d = 0; d < dispatched; d++) fprintf(gen->output, ")");
                        arg_drain_close(gen, expr, &ad);
                    }
                }
                else {
                    const char* c_func_name = call_c_name(gen, func_name);
                    /* The extern table entry the call reaches, by its Aether
                     * name: what its parameters are looked up by (#2915). */
                    const char* ext_name = extern_name_for_call(gen, func_name);

                    // spawn_ActorName(preferred_core) — pass core hint or -1.
                    // Only the generated actor spawner: a user function or
                    // an extern that merely starts with `spawn_` is an
                    // ordinary call (#2126 — `spawn_once(1, 2, p)` was
                    // emitted as `spawn_once(1)`, the rest dropped without
                    // a word, and the C compiler complained).
                    if (strncmp(func_name, "spawn_", 6) == 0 &&
                        strcmp(func_name, "spawn_sandboxed") != 0 &&
                        !(gen->program && find_function_definition_by_name(gen->program, func_name)) &&
                        !is_extern_func(gen, func_name)) {
                        fprintf(gen->output, "%s(", c_func_name);
                        if (expr->child_count > 0 && expr->children[0]) {
                            generate_expression(gen, expr->children[0]);
                        } else {
                            fprintf(gen->output, "-1");
                        }
                        fprintf(gen->output, ")");
                        goto by_name_done;
                    }

                    /* List owned-string element auto-routing (#467).
                     * `list.add(l, heap_string_expr)` (a.k.a.
                     * `list_add_raw` after the Aether wrapper's
                     * `list_add(list_add_raw(...))` dispatch
                     * collapses) lands here. When the second arg is
                     * a heap-classified string expression, route to
                     * `list_add_string_adopted` so the list adopts
                     * the value and releases it at `list.free`
                     * time. Before, the string lived forever in the
                     * list (list_free did not walk elements). */
                    /* List & map heap-string-value auto-routing (#467).
                     *
                     * `list.add(l, heap)` / `map.put(m, k, heap)`
                     * lands here. When the value arg is a heap-
                     * classified string, route to the `_string_owned`
                     * variant so the container retains + releases at
                     * free time. Two callee shapes to handle:
                     *
                     *   - `_raw` externs (`list_add_raw`, `map_put_raw`)
                     *     return `int`. The owned variant also returns
                     *     `int` — direct rewrite.
                     *   - Wrapper functions (`list_add`, `map_put`)
                     *     return `string` (the Go-style `"" | error`
                     *     shape). The owned variant returns `int`, so
                     *     a direct rewrite would change the return
                     *     type and break the caller's
                     *     `err = list.add(...)` assignment. Wrap in
                     *     a ternary that preserves the string-return
                     *     contract: `(owned(...) ? "" : "<err>")`. */
                    /* Classify the callee: list-shape (2 args, value
                     * at index 1) vs map-shape (3 args, value at
                     * index 2); wrapper (`list_add` / `map_put`
                     * returns string) vs raw extern (`list_add_raw`
                     * / `map_put_raw` returns int). */
                    /* An EXPLICIT owned-add whose value is a fresh heap
                     * expression is the same ownership transfer as the
                     * auto-routed `list.add(l, heap)`: the temporary has no
                     * other owner, so the container must adopt it rather
                     * than acquire a second reference (which would leak the
                     * caller's). Routing it through the same branch picks
                     * the adopting entry below; a borrowed / literal /
                     * read-back value falls through to the owning entry,
                     * which is what makes sharing across containers safe. */
                    int is_explicit_owned_list = (strcmp(c_func_name, "list_add_string_owned") == 0);
                    int is_explicit_owned_map  = (strcmp(c_func_name, "map_put_string_owned") == 0);
                    int is_list_shape = (strcmp(c_func_name, "list_add_raw") == 0 ||
                                         strcmp(c_func_name, "list_add") == 0 ||
                                         is_explicit_owned_list);
                    int is_map_shape  = (strcmp(c_func_name, "map_put_raw") == 0 ||
                                         strcmp(c_func_name, "map_put") == 0 ||
                                         is_explicit_owned_map);
                    int is_wrapper    = (strcmp(c_func_name, "list_add") == 0 ||
                                         strcmp(c_func_name, "map_put") == 0);
                    /* `list.set(l, i, v)` owns a string as `list.add` does:
                     * the old element is released, the new one adopted or
                     * taken (list_set_string_adopted / _owned). */
                    int is_set_shape  = (strcmp(c_func_name, "list_set") == 0);
                    /* A closure value (`fn`-typed, not a raw fn-ptr) stored
                     * into a list or a map is heap-boxed (the fn -> ptr
                     * coercion) and the container owns the box and a
                     * reference of its own to the env (#2518), released
                     * when the element goes. A bare fn -> ptr (is_fnptr)
                     * is a code address, not heap; it stays on the raw
                     * path. Decided by closure_container_store_value. */
                    {
                        ASTNode* cval = closure_container_store_value(gen, expr);
                        if (cval) {
                            emit_closure_container_store(gen, expr, cval, ad_call_discarded);
                            goto by_name_done;
                        }
                    }
                    if (is_list_shape || is_map_shape || is_set_shape) {
                        int val_idx           = is_list_shape ? 1 : 2;
                        int expected_arg_count = is_list_shape ? 2 : 3;
                        if (expr->child_count == expected_arg_count) {
                            ASTNode* val = expr->children[val_idx];
                            /* R3: a container element owns its string. The
                             * value is taken (moved when fresh or a local's
                             * last use, else retained; a literal is pinned)
                             * and the container adopts that reference, which
                             * it releases when the element is replaced or
                             * removed or the container is freed. So does a
                             * counted string returned as `ptr` (`@heap`,
                             * `string.from_int`): the call hands it over. */
                            /* R5: a literal is pinned (R1), so a list
                             * adds it taking nothing and never releases
                             * it: the plain add of the pinned string, an
                             * element the list does not own. A set or a
                             * put replaces an element, so it keeps the
                             * owning entry. */
                            if (is_list_shape && !is_explicit_owned_list && val &&
                                val->type == AST_LITERAL && val->value && val->node_type &&
                                val->node_type->kind == TYPE_STRING) {
                                fprintf(gen->output, "%s((void*)(", c_func_name);
                                generate_expression(gen, expr->children[0]);
                                fprintf(gen->output, "), (void*)");
                                emit_string_literal_node(gen, val);
                                fprintf(gen->output, ")");
                                goto by_name_done;
                            }
                            if (val && val->node_type &&
                                (val->node_type->kind == TYPE_STRING ||
                                 (val->node_type->kind == TYPE_PTR && is_heap_string_expr(gen, val)))) {
                                TempSeq s;
                                seq_open(gen, &s);
                                const char* cc = seq_let(gen, &s, "void*", "_ae_cc");
                                fprintf(gen->output, "(void*)(");
                                generate_expression(gen, expr->children[0]);
                                fprintf(gen->output, ")");
                                seq_next(gen, &s);
                                const char* ck = NULL;
                                if (is_set_shape) {
                                    ck = seq_let(gen, &s, "int", "_ae_ci");
                                    fprintf(gen->output, "(");
                                    generate_expression(gen, expr->children[1]);
                                    fprintf(gen->output, ")");
                                    seq_next(gen, &s);
                                } else if (!is_list_shape) {
                                    /* The key as it is, an AetherString with
                                     * its length or a plain char*: the map
                                     * reads either shape (#2469). */
                                    ck = seq_let(gen, &s, "const char*", "_ae_ck");
                                    fprintf(gen->output, "(const char*)(");
                                    generate_expression(gen, expr->children[1]);
                                    fprintf(gen->output, ")");
                                    seq_next(gen, &s);
                                }
                                const char* cv = seq_let(gen, &s, "void*", "_ae_cv");
                                fprintf(gen->output, "(void*)");
                                emit_string_take(gen, val, NULL);
                                seq_next(gen, &s);
                                if (is_list_shape) {
                                    fprintf(gen->output, "%s(%s, %s)",
                                            is_wrapper ? "_aether_list_add_adopted" : "_aether_list_add_take",
                                            cc, cv);
                                } else if (is_set_shape) {
                                    fprintf(gen->output, "list_set_string_adopted(%s, %s, %s)", cc, ck, cv);
                                } else {
                                    /* The key is borrowed for the put (the
                                     * map keeps a reference of its own, or a
                                     * copy of a plain C string): a fresh one
                                     * is the call's argument temporary,
                                     * released after the put (#3549). */
                                    fprintf(gen->output, "%s(%s, %s, %s)",
                                            is_wrapper ? "_aether_map_put_adopted" : "_aether_map_put_take",
                                            cc, ck, cv);
                                }
                                seq_close(gen, &s);
                                goto by_name_done;
                            }
                        }
                    }

                    /* A trusted call in an enforced block goes through its
                     * wrapper (codegen.c emit_sandbox_trust_wrappers), which
                     * has the same signature, so everything below that is
                     * keyed on the callee still holds. */
                    if (gen->uses_sandbox) {
                        int tsite = sandbox_trust_site_of_call(expr);
                        ASTNode* tdef = tsite ? sandbox_trust_target(gen, expr) : NULL;
                        if (tdef) {
                            c_func_name = sandbox_trust_wrapper_name(tdef, tsite);
                        }
                    }
                    /* R4: an `@heap` extern's string is adopted once, so
                     * the caller owns a counted string whatever C made. */
                    ASTNode* ext_decl = ext_name ? find_extern_declaration_in_scope(gen, ext_name)
                                                 : NULL;
                    int adopt = ext_decl && ext_decl->annotation &&
                                annotation_has_marker(ext_decl->annotation, "heap_return") &&
                                expr->node_type && expr->node_type->kind == TYPE_STRING;
                    if (adopt) fprintf(gen->output, "aether_string_adopt(");
                    fprintf(gen->output, "%s(", c_func_name);
                    int arg_printed = 0;
                    // Auto-inject builder context for builder functions
                    // (functions with _ctx: ptr as first param). Inject only
                    // when the user's arg count is exactly one less than the
                    // function's declared param count — that means the user
                    // omitted _ctx and expects the codegen to fill it in.
                    // If the user-arg count matches the param count exactly,
                    // they passed _ctx explicitly (e.g. forwarding from a
                    // surrounding builder body) and we trust them.
                    //
                    // _aether_ctx_get() returns NULL at the top of the stack,
                    // so a top-level builder call gets NULL injected, which
                    // builders that ignore _ctx (like std.host's manifest
                    // builders) handle correctly. That's what makes the
                    // outermost call in `abi() { describe("trading") { ... }
                    // }` work.
                    {
                        // builder_funcs registry is keyed on the underscored form.
                        const char* bf_normalized = codegen_normalise_callee(func_name);
                        int is_builder = 0;
                        for (int bi = 0; bi < gen->builder_func_count; bi++) {
                            if (strcmp(gen->builder_funcs[bi], bf_normalized) == 0) {
                                is_builder = 1;
                                break;
                            }
                        }
                        /* The registry is keyed by name, so a builder named
                         * `log` in one module made every bare `log` a
                         * builder call, the extern another module binds
                         * under that name included: ae3d.lightgrid's
                         * `extern log(x: float)` was called with the
                         * builder context first (Low Water's crew log). A
                         * call that reaches an extern in its own scope
                         * takes that extern's parameters. */
                        if (is_builder && ext_decl) {
                            ASTNode* first = ext_decl->child_count > 0 ? ext_decl->children[0] : NULL;
                            if (!first || !first->value || strcmp(first->value, "_ctx") != 0)
                                is_builder = 0;
                        }
                        if (is_builder) {
                            // Find the function's declared param count (counting
                            // both regular function params and extern params).
                            int declared_params = -1;
                            ASTNode* program = gen->program;
                            for (int fi = 0; program && fi < program->child_count; fi++) {
                                ASTNode* fdef = program->children[fi];
                                if (!fdef || !fdef->value) continue;
                                int matches = (strcmp(fdef->value, bf_normalized) == 0);
                                if (matches && (fdef->type == AST_FUNCTION_DEFINITION
                                             || fdef->type == AST_EXTERN_FUNCTION
                                             || fdef->type == AST_BUILDER_FUNCTION)) {
                                    /* Parameters only: a `where` contract on
                                     * one is an AST_REQUIRES_CLAUSE among
                                     * them (as are `requires`/`ensures`), and
                                     * counting it made `set_n(_ctx, n: int
                                     * where n >= 0)` look like three
                                     * parameters, so the bare `set_n(3)` in a
                                     * trailing block got no _ctx and gcc
                                     * reported too few arguments (#2706).
                                     * An extern's children are all
                                     * parameters, as its registry entry
                                     * counts them; fn_param_count knows
                                     * only a definition's parameter nodes
                                     * and would count none. */
                                    declared_params = fdef->type == AST_EXTERN_FUNCTION
                                        ? fdef->child_count
                                        : fn_param_count(fdef);
                                    break;
                                }
                            }
                            // If we couldn't find the definition (e.g. extern
                            // imported via std.host that's not in program->children),
                            // fall back to "always inject" — the original behavior.
                            // The looser rule may break in pathological cases but
                            // works for our manifest builders.
                            int user_args = 0;
                            for (int ai = 0; ai < expr->child_count; ai++) {
                                ASTNode* a = expr->children[ai];
                                /* Trailing DSL blocks aren't user args. */
                                if (a && a->type == AST_CLOSURE && a->value
                                  && strcmp(a->value, "trailing") == 0) continue;
                                user_args++;
                            }
                            int should_inject =
                                (declared_params < 0)
                             || (user_args == declared_params - 1);
                            if (should_inject) {
                                fprintf(gen->output, "_aether_ctx_get()");
                                arg_printed++;
                            }
                        }
                    }
                    for (int i = 0; i < expr->child_count; i++) {
                        ASTNode* arg = expr->children[i];
                        // Skip trailing DSL blocks that are just inline syntax sugar
                        // (value == "trailing" AND function doesn't expect fn param)
                        if (arg && arg->type == AST_CLOSURE &&
                            arg->value && strcmp(arg->value, "trailing") == 0) {
                            // Check if function expects this arg as fn type
                            // by looking up the function definition
                            int func_wants_fn = 0;
                            {
                                ASTNode* fdef = find_function_definition_by_name(gen->program, func_name);
                                if (fdef) {
                                    int pi = 0;
                                    for (int fj = 0; fj < fdef->child_count; fj++) {
                                        ASTNode* p = fdef->children[fj];
                                        if (p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK) continue;
                                        if (pi == i && p->node_type &&
                                            p->node_type->kind == TYPE_FUNCTION) {
                                            func_wants_fn = 1;
                                        }
                                        pi++;
                                    }
                                }
                            }
                            if (!func_wants_fn) continue; // skip DSL trailing block
                        }
                        if (arg_printed > 0) fprintf(gen->output, ", ");
                        // Cast int→void* when param expects void* (TYPE_PTR).
                        // Check extern registry first, then user-defined function params.
                        TypeKind expected = ext_name ? lookup_extern_param_kind(gen, ext_name, arg_printed)
                                                      : TYPE_UNKNOWN;
                        /* For TYPE_FUNCTION params we also need the full
                         * Type* so we can read `is_fnptr` — the boxing
                         * coercions below only apply to the closure
                         * shape (is_fnptr=0), NOT to raw C fn pointers
                         * declared as `fn(T1, T2, ...) -> R` (is_fnptr=1,
                         * storage = void*). Without this gate, passing
                         * a bare named function to a `fn(args)->ret`
                         * param would emit an _AeClosure struct literal
                         * where the receiver expects void*. */
                        Type* expected_type = NULL;
                        if (expected == TYPE_UNKNOWN) {
                            // Look up user-defined function's param type.
                            // Try both the original call-site name and the
                            // dot-normalized C name so merged stdlib wrappers
                            // (e.g. list.add -> list_add in the program AST)
                            // also get their ptr params auto-cast.
                            /* A definition is never spelt with a dot in the
                               merged program, so the dotted call-site name can
                               only match through its normalised form. */
                            {
                                ASTNode* fdef = find_function_definition_by_name(gen->program, func_name);
                                if (!fdef) fdef = find_function_definition_by_name(gen->program, c_func_name);
                                if (fdef) {
                                    int pi = 0;
                                    for (int fj = 0; fj < fdef->child_count; fj++) {
                                        ASTNode* fp = fdef->children[fj];
                                        if (fp->type == AST_GUARD_CLAUSE || fp->type == AST_BLOCK) continue;
                                        if (pi == arg_printed && fp->node_type) {
                                            expected = fp->node_type->kind;
                                            expected_type = fp->node_type;
                                        }
                                        pi++;
                                    }
                                }
                            }
                        }
                        int expected_is_fnptr_form = (expected == TYPE_FUNCTION &&
                            expected_type && expected_type->is_fnptr);
                        /* #2677: an extern's typed fn-pointer parameter
                         * (`fn(int)`) is a plain C function pointer: C has
                         * no closures, so a bare function passed to it goes
                         * in as its address, the C `as fn(int)` produces.
                         * Read from the extern's own parameter type, since
                         * `expected_type` is kept to user-function params
                         * (see the va_list note below). As a closure it
                         * named an adapter nothing emitted, and handed C an
                         * _AeClosure where it reads a function pointer. */
                        if (!expected_is_fnptr_form && expected == TYPE_FUNCTION && !expected_type) {
                            Type* ext_fn = ext_name ? lookup_extern_param_type(gen, ext_name, arg_printed) : NULL;
                            if (ext_fn && ext_fn->is_fnptr) expected_is_fnptr_form = 1;
                        }
                        /* #1033: tuple literal → by-value `_tuple_*` struct
                         * for a tuple-typed extern parameter. The element
                         * list comes from the registry's full param type,
                         * falling back to the tuple type the typechecker
                         * stamped on the literal. Each element gets an
                         * explicit cast to its field's C type, so Aether
                         * doubles land in `float` fields and ints in
                         * `unsigned char` ones without warnings. */
                        Type* tuple_param = NULL;
                        if (arg->type == AST_TUPLE_LITERAL) {
                            if (expected == TYPE_TUPLE) {
                                tuple_param = ext_name ? lookup_extern_param_type(gen, ext_name, arg_printed)
                                                       : NULL;
                            }
                            /* The literal's own tuple type, where the
                             * parameter takes the tuple itself: one going
                             * into a `(T, U)?` is wrapped below (#3003, a
                             * tuple literal has its type wherever it is). */
                            if ((!tuple_param || tuple_param->kind != TYPE_TUPLE) &&
                                expected != TYPE_OPTIONAL && arg->node_type &&
                                arg->node_type->kind == TYPE_TUPLE) {
                                tuple_param = arg->node_type;
                            }
                        }
                        /* #1244: a `va_list` parameter receives the va_list
                         * itself. va_start() yields a cookie that POINTS at the
                         * function's `va_list` (so it can be passed around as a
                         * plain ptr), and va_arg / va_end already dereference
                         * it. Forwarding to a C `v*` callee has to do the same,
                         * or vprintf reads the cookie as if it were the
                         * argument list: it compiles clean and prints garbage.
                         *
                         * Looked up separately rather than by widening
                         * `expected_type` to externs: that variable gates the
                         * fn-ptr, optional-coercion and tuple branches below,
                         * which have only ever seen user-function params. */
                        Type* extern_param_t =
                            ext_name ? lookup_extern_param_type(gen, ext_name, arg_printed) : NULL;
                        Type* fresh_t = arg_taken_by_call(gen, func_name, arg_printed)
                                            ? NULL
                                            : fresh_composite_arg_type(gen, arg,
                                                  ext_name ? extern_param_t : expected_type);
                        /* #3951: a named function's address into the
                         * function pointer parameter of an extern a C
                         * header declares goes through `void*`, which C
                         * converts to the header's pointer type (qsort's
                         * comparator takes `const void*`, which no Aether
                         * type spells); an extern whose prototype Aether
                         * emits gets the cast to its own parameter type
                         * (the fn_addr emit). */
                        int header_fn_addr = ext_name && arg->type == AST_IDENTIFIER &&
                                             arg->annotation &&
                                             strcmp(arg->annotation, "fn_addr") == 0 &&
                                             is_fnptr_type(arg->node_type) &&
                                             extern_header_owns_prototype(gen, ext_name);
                        if (header_fn_addr) {
                            fprintf(gen->output, "((void*)");
                            generate_expression(gen, arg);
                            fprintf(gen->output, ")");
                        } else if (fresh_t) {
                            emit_composite_arg_temp(gen, arg, fresh_t);
                        } else if (array_literal_arg_temp(gen, arg)) {
                        } else if (ext_name && arg->node_type &&
                                   is_string_seq_ptr_type(arg->node_type) &&
                                   is_retain_extern_param(gen, ext_name, arg_printed)) {
                            /* #3086: an `@retain` extern keeps the sequence
                             * (std's `string.seq_cons` its tail), so the call
                             * hands it a reference of its own, as it does a
                             * string or a closure (R4): a fresh one as it
                             * is, a place's retained. */
                            emit_seq_take(gen, arg);
                        } else
                        if (extern_param_t && extern_param_t->c_alias &&
                            strcmp(extern_param_t->c_alias, "va_list") == 0) {
                            fprintf(gen->output, "*(va_list*)(");
                            generate_expression(gen, arg);
                            fprintf(gen->output, ")");
                        } else
                        if (tuple_param && tuple_param->kind == TYPE_TUPLE) {
                            fprintf(gen->output, "(%s){", get_c_type(tuple_param));
                            for (int ti = 0; ti < arg->child_count; ti++) {
                                if (ti > 0) fprintf(gen->output, ", ");
                                Type* et = (ti < tuple_param->tuple_count)
                                           ? tuple_param->tuple_types[ti] : NULL;
                                fprintf(gen->output, "(%s)(",
                                        et ? get_c_type(et) : "int");
                                generate_expression(gen, arg->children[ti]);
                                fprintf(gen->output, ")");
                            }
                            fprintf(gen->output, "}");
                        } else
                        if (expected_type && expected_type->kind == TYPE_OPTIONAL &&
                            needs_optional_coerce(arg, expected_type)) {
                            /* #340: a bare `T` (or `none`) flowing into a
                             * `T?` parameter — wrap it into the `ae_opt_T`
                             * struct so the C argument matches the param
                             * slot. The typedef was already emitted by the
                             * collect_optional_typedefs pre-pass (it walks
                             * param-node types), so this never emits one
                             * mid-expression. */
                            emit_optional_coerced(gen, arg, expected_type);
                        } else if (expected_type && expected_type->kind == TYPE_SUM &&
                                   needs_sum_coerce(arg, expected_type)) {
                            /* #914: a variant struct flowing into a sum
                             * parameter wraps into the tagged union. */
                            emit_sum_coerced(gen, arg, expected_type);
                        } else if (emit_float_to_int(gen, arg,
                                                     ext_name ? extern_param_t : expected_type)) {
                            /* #3524: a float into an integer parameter
                             * saturates, as `v as int` does. */
                        } else if (expected == TYPE_PTR && arg->node_type &&
                            arg->node_type->kind == TYPE_FUNCTION &&
                            !arg->node_type->is_fnptr) {
                            /* Closure (`_AeClosure` struct) → ptr slot.
                             * Heap-box the struct so the receiver can
                             * stash it in a list/map/struct ptr field
                             * with the env slot intact, and the
                             * inverse coercion (TYPE_FUNCTION expected,
                             * TYPE_PTR arg, below) can recover it.
                             *
                             * `is_fnptr=1` means the source is a raw C
                             * function pointer (produced by `expr as
                             * fn(...)` casts — storage is `void*`, not
                             * `_AeClosure`); that path falls through
                             * to the default identity emit, which is
                             * the established working behaviour from
                             * tests/regression/test_fn_address_via_as_fn.ae
                             * (Aether-fn address handed to qsort, etc.).
                             * The filing's repro (fn_ptr_coercion.md)
                             * was on the is_fnptr=0 closure path —
                             * a `fn`-typed local that's a real
                             * _AeClosure struct value.
                             *
                             * Pre-fix: `fn`-typed local arg into a
                             * `ptr` slot caused gcc "expected void* but
                             * argument is of type _AeClosure" — silent
                             * type-check accept, hard fail at C compile.
                             *
                             * R3, R4: a parameter that keeps it (`@keep`,
                             * an extern's `@retain`) is given a heap box
                             * holding a reference of its own. Any other
                             * reads the box only during the call, so it
                             * gets one on this stack frame (a compound
                             * literal of the enclosing block, #2523) and
                             * the closure's env stays its owner's: a
                             * literal's is released after the call by the
                             * drain, a local's at its scope end. */
                            emit_closure_box_argument(
                                gen, arg, call_param_keeps(gen, ext_name ? ext_name : func_name, arg_printed));
                        } else if (expected == TYPE_FUNCTION &&
                                   !expected_is_fnptr_form &&
                                   !(arg->node_type && arg->node_type->is_fnptr)) {
                            /* The receiver slot is `fn` (an _AeClosure
                             * struct — bare `fn` with no signature).
                             * The raw-fnptr form `fn(T1, ...) -> R`
                             * (expected_is_fnptr_form) is `void*`-shaped
                             * and falls through to the default emit:
                             * a bare named function decays to its
                             * address, which the C side reads as
                             * `void*`. The argument shape can be:
                             *
                             *   (a) a bare named function — emit a
                             *       struct literal with env=NULL so
                             *       the receiver gets a real
                             *       _AeClosure value.
                             *   (b) a `fn`-typed local — already an
                             *       _AeClosure; pass through.
                             *   (c) a `ptr` value (boxed closure
                             *       recovered from list/map/struct
                             *       field) — unbox.
                             *
                             * Pre-fix: (a) caused gcc "expected
                             * _AeClosure but argument is of type int
                             * (*)(void)" — the silent type-check pass
                             * that the fn_ptr_coercion.md filing
                             * surfaced. */
                            /* #1657: use the shared helper rather than an
                             * inline whole-program scan. This site had its own
                             * copy of that loop, so it kept substituting an
                             * adapter for a name that is really a PARAMETER of
                             * the enclosing function — see bare_top_level_fn
                             * for why a local binding must win. Duplicating
                             * the search is what let the scope rule be fixed
                             * in one place and still be violated here. */
                            int arg_is_bare_fn = bare_top_level_fn(gen, arg) != NULL;
                            if (arg_is_bare_fn) {
                                const char* bn = arg && arg->value ? arg->value : NULL;
                                if (bn) register_bare_fn_adapter(gen, bn);
                                fprintf(gen->output,
                                        "(_AeClosure){ .fn = (void(*)(void))_aether_bare_adapter_%s, .env = NULL }",
                                        bn ? bn : "unknown");
                            } else if (arg->node_type && arg->node_type->kind == TYPE_PTR) {
                                fprintf(gen->output, "_aether_unbox_closure(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            } else if (ext_name && is_retain_extern_param(gen, ext_name, arg_printed)) {
                                /* R4: an `@retain` extern keeps the closure,
                                 * so the call hands it a reference. */
                                emit_closure_take(gen, arg);
                            } else {
                                generate_expression(gen, arg);
                            }
                        } else if (ext_name && arg->node_type && arg->node_type->kind == TYPE_STRING &&
                                   (expected == TYPE_STRING || expected == TYPE_PTR) &&
                                   is_retain_extern_param(gen, ext_name, arg_printed) &&
                                   !call_frees_arg(gen, codegen_normalise_callee(ext_name)) &&
                                   arg->type != AST_LITERAL && !is_heap_string_expr(gen, arg)) {
                            /* R4: an `@retain` extern keeps the string, so the
                             * call hands it a reference of its own (a fresh
                             * one is handed over as it is). A free consumes
                             * the place's own reference instead. */
                            int header = is_aether_extern_param(gen, ext_name, arg_printed) ||
                                         is_stdlib_string_aware_extern(c_func_name);
                            fprintf(gen->output, "%s%saether_uniform_heap_str((const char*)(",
                                    expected == TYPE_PTR ? "(void*)" : "",
                                    header ? "(" : "aether_string_data(");
                            generate_expression(gen, arg);
                            fprintf(gen->output, "), 0))");
                        } else if (emit_int_ptr_bridged(gen, arg, expected)) {
                            /* int <-> ptr parameter: cast emitted. */
                        } else if (expected == TYPE_PTR && arg->node_type &&
                                   arg->node_type->kind == TYPE_STRING) {
                            /* A string-aware C function (string_*, aether_string_*)
                             * takes the string as it is held, as for a `string`
                             * parameter, and so does an `@aether` one. */
                            int header = ext_name && (is_aether_extern_param(gen, ext_name, arg_printed) ||
                                                      is_stdlib_string_aware_extern(c_func_name));
                            if (arg->type == AST_LITERAL && !header) {
                                /* A literal used as a `ptr` is its static C
                                 * characters, whoever receives it, uncast so a
                                 * printf-family format keeps its -Wformat
                                 * check (#1252); an Aether function's `ptr`
                                 * may pass it on to C (#1244). */
                                emit_string_literal_chars(gen, arg);
                            } else if (ext_name && !header) {
                                /* R4: a string handed to C as a `ptr` is its
                                 * characters, as a `string` parameter's is
                                 * (#297). */
                                fprintf(gen->output, "(void*)aether_string_data(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            } else if (!ext_name) {
                                /* An Aether function's `ptr`: a pinned string
                                 * (a literal held in a local, a parameter or a
                                 * field) is its C characters, as the literal
                                 * itself is just above and as a `-> ptr`
                                 * return of one is (#2967); a counted string
                                 * is the string as it is held, as in 0.817. */
                                fprintf(gen->output, "aether_str_as_ptr_result(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            } else {
                                /* An `@aether` C parameter: the string as it
                                 * is held. The cast silences C's "discards
                                 * qualifiers". */
                                fprintf(gen->output, "(void*)(");
                                generate_expression(gen, arg);
                                fprintf(gen->output, ")");
                            }
                        } else if (arg->node_type && !is_stdlib_string_aware_extern(c_func_name) &&
                                   ((ext_name && expected == TYPE_STRING &&
                                     (arg->node_type->kind == TYPE_STRING ||
                                      arg->node_type->kind == TYPE_PTR) &&
                                     !is_aether_extern_param(gen, ext_name, arg_printed)) ||
                                    (arg->node_type->kind == TYPE_STRING &&
                                     is_vararg_call_position(gen, func_name, arg_printed)))) {
                            // The Aether-side value typed `string` may be a
                            // wrapped AetherString* (from string.from_int,
                            // string_concat_wrapped, fs.read_binary, etc.)
                            // or a bare const char* (literal, string_concat).
                            // A naive C extern's `const char*` parameter
                            // expects payload bytes — passing the AetherString
                            // header pointer leaks magic+refcount+lengths
                            // into memcpy/strlen calls on the C side.
                            //
                            // aether_string_data() dispatches on the magic
                            // header: returns ->data for wrapped strings,
                            // the bare pointer for plain char*. Idempotent
                            // on either shape.
                            //
                            // Skipped for:
                            //   1. stdlib externs that already go through
                            //      str_data/str_len internally (they need
                            //      the header to recover the stored length
                            //      on binary content). See
                            //      is_stdlib_string_aware_extern below.
                            //   2. params declared `name: @aether string`
                            //      — receiver is Aether-emitted C and
                            //      dispatches on AetherString magic via
                            //      str_len. Without this, binary content
                            //      with embedded NULs strlen-truncates at
                            //      the boundary (#351).
                            // Closes #297. A string in a C-variadic `...`
                            // goes as its characters too, an extern's
                            // (`printf(fmt, s)`, #2914) or an Aether
                            // variadic function's, whose `va_arg` or
                            // forwarded `va_list` reads it as C does.
                            /* A literal goes as its C literal, which also
                             * keeps -Wformat reading a printf-family format
                             * (#1252). */
                            emit_string_as_c_chars(gen, arg);
                        } else if (expected == TYPE_STRING && !order_bound(arg) &&
                                   string_field_handoff_kind(gen, func_name, arg_printed, arg)) {
                            /* The callee frees what it is handed: the field
                             * gives its reference up (callee_consumes_string_arg). */
                            emit_string_field_handoff(gen, arg);
                        } else {
                            generate_sized_array_argument(gen, arg, expected_type);   /* #2723 */
                        }
                        arg_printed++;
                    }
                    // Defer functions get (void*)0 as last arg when called
                    // without trailing block, the config its block filled
                    // when emit_builder_call emits one with it.
                    if (is_builder_func_reg(gen, func_name)) {
                        if (arg_printed > 0) fprintf(gen->output, ", ");
                        fprintf(gen->output, "%s", expr == g_builder_cfg_call && g_builder_cfg_var
                                                       ? g_builder_cfg_var : "(void*)0");
                    }
                    fprintf(gen->output, adopt ? "))" : ")");
                }
            by_name_done:
                arg_drain_close(gen, expr, &nad);
            }
            break;

        case AST_STRING_INTERP: {
            // Children alternate: AST_LITERAL (string) and expression nodes.
            // Two modes:
            //   1. interp_as_printf: emit printf() directly (used by print/println)
            //   2. default: emit snprintf+malloc → returns (void*) heap string (TYPE_PTR)
            //
            // The printf mode is for THIS interpolation only. The flag is taken
            // down before any segment is generated, so an interpolation nested
            // in a segment — `println("${f("${base}/x")}")` — builds its
            // string; left up, it printed to stdout and handed `f` printf's
            // return count as a pointer.
            int as_printf = gen->interp_as_printf;
            gen->interp_as_printf = 0;

            // Helper macro: emit the format string for both modes
            #define EMIT_INTERP_FMT() do { \
                for (int i = 0; i < expr->child_count; i++) { \
                    ASTNode* ch = expr->children[i]; \
                    if (interp_segment_is_text(ch)) { \
                        /* Decoded bytes, escaped for C as a plain literal \
                         * is; never read again as escapes (#2512). A NUL \
                         * of the text is a `%c` fed a 0 (#2520). */ \
                        emit_c_string_bytes(gen, ch->value ? ch->value : "", \
                                            (size_t)ast_literal_length(ch), 1); \
                    } else { \
                        /* #3527: by the kind's own conversion; a type with \
                         * none is a compile error, where it was a `%d`. */ \
                        switch (print_fmt_of(ch->node_type)) { \
                            case PF_INT:      fprintf(gen->output, "%%d");  break; \
                            case PF_UINT:     fprintf(gen->output, "%%u");  break; \
                            case PF_LONG:     fprintf(gen->output, "%%lld"); break; \
                            case PF_ULONG:    fprintf(gen->output, "%%llu"); break; \
                            case PF_DURATION: fprintf(gen->output, "%%D"); break; \
                            case PF_DOUBLE:   fprintf(gen->output, "%%g");  break; \
                            case PF_LDOUBLE:  fprintf(gen->output, "%%Lg"); break; \
                            case PF_BOOL: case PF_STRING: fprintf(gen->output, "%%s"); break; \
                            case PF_NONE: \
                                print_fmt_refuse(gen, ch, "an interpolation"); \
                                fprintf(gen->output, "%%d"); \
                                break; \
                        } \
                    } \
                } \
            } while(0)

            // Helper macro: emit the arguments for both modes
            #define EMIT_INTERP_ARGS() do { \
                for (int i = 0; i < expr->child_count; i++) { \
                    ASTNode* ch = expr->children[i]; \
                    if (interp_segment_is_text(ch)) { \
                        emit_text_nul_args(gen, ch); \
                        continue; \
                    } \
                    fprintf(gen->output, ", "); \
                    PrintFmt pf = print_fmt_of(ch->node_type); \
                    if (pf == PF_BOOL) { \
                        interp_emit_segment(gen, ch, it_names[i]); \
                        fprintf(gen->output, " ? \"true\" : \"false\""); \
                    } else if (pf == PF_STRING) { \
                        /* As held, an AetherString or a char*: the \
                         * formatter writes it by its length (#2521). */ \
                        fprintf(gen->output, "(const void*)("); \
                        interp_emit_segment(gen, ch, it_names[i]); \
                        fprintf(gen->output, ")"); \
                    } else if (pf == PF_NONE) { \
                        /* Refused by the format above. */ \
                        fprintf(gen->output, "0"); \
                    } else if (pf == PF_DURATION) { \
                        /* #3526: the formatter writes its text (%D). */ \
                        fprintf(gen->output, "(long long)("); \
                        interp_emit_segment(gen, ch, it_names[i]); \
                        fprintf(gen->output, ")"); \
                    } else if (pf == PF_INT || pf == PF_LONG || pf == PF_ULONG) { \
                        /* As the conversion reads it: an int stored wider \
                         * (a single-scalar message field rides the \
                         * intptr_t payload slot) narrowed to the int %d \
                         * expects, a 64-bit one as the long long %lld and \
                         * %llu take. */ \
                        fprintf(gen->output, "%s", print_fmt_arg_cast(pf)); \
                        interp_emit_segment(gen, ch, it_names[i]); \
                    } else { \
                        /* A uint32 is the unsigned int %u reads, a float \
                         * promotes to the double %g reads. */ \
                        interp_emit_segment(gen, ch, it_names[i]); \
                    } \
                } \
            } while(0)

            /* Segments become C varargs, and C leaves argument evaluation
             * order unspecified: gcc evaluates right to left, so
             * `"${bump(c)} ${bump(c)} ${bump(c)}"` printed `3 2 1` (#2195).
             * Once any segment has a side effect, every segment is
             * evaluated into a temp in source order ahead of the printf /
             * _aether_interp call (a pure read on either side of the
             * impure one observes it). An all-pure interpolation stays
             * inline, so the common `"${name} is ${age}"` costs nothing
             * extra.
             *
             * Independently, a heap-producing CALL segment
             * ("[${string.join(parts, ",")}]") is a temporary nothing owns:
             * it is bound to a temp so it can be freed after the consumer
             * has read it, or it leaks once per interpolation. Identifiers
             * are never freed (their owner frees them); only calls the
             * classifier proves heap-producing qualify. Same
             * registry-substitution pattern as the closure-env and
             * call-argument drains above. */
            int it_saved = g_arg_drain_count;
            int it_hoist_upto = interp_order_hoist_boundary(expr);
            const char** it_names = (const char**)calloc(
                (size_t)(expr->child_count > 0 ? expr->child_count : 1),
                sizeof(const char*));
            int* it_heap = (int*)calloc(
                (size_t)(expr->child_count > 0 ? expr->child_count : 1),
                sizeof(int));
            if (!it_names || !it_heap) {
                fprintf(stderr, "Fatal: out of memory hoisting interpolation segments\n");
                exit(1);
            }
            /* Printed, the temps are a block's locals (print is a statement);
             * as a value they are a sequence's (#2765). */
            int it_hoisted = 0;
            TempSeq it_seq;
            for (int di = 0; di < expr->child_count; di++) {
                ASTNode* ch = expr->children[di];
                if (interp_segment_is_text(ch)) continue;
                int heap = interp_segment_is_heap_call(gen, ch);
                if (!heap && di > it_hoist_upto) continue;
                const char* ctype = interp_temp_c_type(ch->node_type);
                if (!ctype) continue;   /* no scalar/string temp shape: leave inline */
                /* R3: a string read from a place a later segment can store
                 * into is evaluated ahead holding a reference of its own,
                 * released once the interpolation has read it. */
                int held = !heap && string_reads_place(gen, ch) &&
                           !(module_string_var_read(gen, ch) && hoist_ready(gen));   /* #3522 */
                if (it_hoisted == 0) {
                    if (as_printf) fprintf(gen->output, "{ ");
                    else seq_open(gen, &it_seq);
                }
                it_hoisted++;
                char* nm = arg_drain_mint_name();
                if (as_printf) fprintf(gen->output, "%s %s = ", ctype, nm);
                else seq_let_named(gen, &it_seq, ctype, nm);
                fprintf(gen->output, held ? "(%s)aether_uniform_heap_str((const char*)(" : "(%s)(",
                        ctype);
                generate_expression(gen, ch);
                fprintf(gen->output, held ? "), 0)" : ")");
                if (as_printf) fprintf(gen->output, "; ");
                else seq_next(gen, &it_seq);
                arg_drain_bind(ch, nm);   /* registry owns nm; truncate frees it */
                it_names[di] = nm;
                it_heap[di] = heap || held;
            }
            if (as_printf) {
                // Mode 1: written to stdout (for print/println), by the
                // runtime formatter so a string segment keeps its NULs; 2
                // is println, whose newline ends the format (#2521)
                fprintf(gen->output, "_aether_interp_print(\"");
                EMIT_INTERP_FMT();
                if (as_printf == 2) fprintf(gen->output, "\\n");
                fprintf(gen->output, "\"");
                EMIT_INTERP_ARGS();
                fprintf(gen->output, ")");
            } else {
                // Mode 2: heap-allocated C string — always use portable helper function
                const char* it_r = NULL;
                if (it_hoisted > 0) {
                    it_r = seq_let(gen, &it_seq, "const char*", "_ae_it_r");
                }
                fprintf(gen->output, "_aether_interp(\"");
                EMIT_INTERP_FMT();
                fprintf(gen->output, "\"");
                EMIT_INTERP_ARGS();
                fprintf(gen->output, ")");
                if (it_hoisted > 0) {
                    for (int di = 0; di < expr->child_count; di++) {
                        if (it_names[di] && it_heap[di]) {
                            seq_next(gen, &it_seq);
                            fprintf(gen->output, "aether_heap_str_free(%s)", it_names[di]);
                        }
                    }
                    seq_next(gen, &it_seq);
                    fprintf(gen->output, "%s", it_r);
                    seq_close(gen, &it_seq);
                }
            }
            if (it_hoisted > 0) {
                if (as_printf) {
                    fprintf(gen->output, "; ");
                    for (int di = 0; di < expr->child_count; di++) {
                        if (it_names[di] && it_heap[di]) {
                            fprintf(gen->output, "aether_heap_str_free(%s); ", it_names[di]);
                        }
                    }
                    fprintf(gen->output, "}");
                }
                arg_drain_truncate(it_saved);
            }
            free(it_names);
            free(it_heap);
            gen->interp_as_printf = as_printf;

            #undef EMIT_INTERP_FMT
            #undef EMIT_INTERP_ARGS
            break;
        }

        case AST_ACTOR_REF:
            if (!expr->value) { fprintf(gen->output, "NULL"); break; }
            if (strcmp(expr->value, "self") == 0) {
                if (gen->current_actor) {
                    // Inside actor handler: self is the function parameter
                    fprintf(gen->output, "(ActorBase*)self");
                } else {
                    fprintf(gen->output, "NULL /* self outside actor */");
                }
            } else {
                fprintf(gen->output, "%s", expr->value);
            }
            break;
        
        case AST_NAMED_ARG:
            // Named argument: emit just the value (name is for readability)
            if (expr->child_count > 0) {
                generate_expression(gen, expr->children[0]);
            }
            break;

        case AST_ARRAY_LITERAL:
            /* Context-sensitive literal: when the typechecker stamped
             * `*StringSeq` on this literal (LHS of a variable decl
             * typed `*StringSeq`), emit a right-fold cons chain
             * instead of a static array initialiser. `[]` lowers to
             * `string_seq_empty()` (NULL); `[a, b, c]` lowers to
             * `string_seq_cons("a", string_seq_cons("b", string_seq_cons("c", string_seq_empty())))`.
             * Same source syntax, two C lowerings — see typechecker.c
             * AST_VARIABLE_DECLARATION case for the type-stamping
             * branch and docs/sequences.md § Literal disambiguation
             * for the user-visible rule. */
            if (is_string_seq_ptr_type(expr->node_type)) {
                /* #1417: two or more elements need the tail dropped as the
                 * chain is built. `string_seq_cons` takes its OWN retain on
                 * the tail, so the canonical builder is
                 * `cons(h, t); string_seq_free(t)`. The nested-expression
                 * form has no name for the intermediate results, so nothing
                 * ever dropped them: every cell but the head ended at
                 * refcount 2, and a correct `string_seq_free(head)` stopped
                 * at the first cell that stayed >0 (the shared-tail
                 * protection), leaking the rest.
                 *
                 * Fold into a local instead, dropping each handle after the
                 * next cell has retained it. Elements are evaluated into
                 * temps in SOURCE order first, so an element with a side
                 * effect still runs left to right even though the chain is
                 * built right to left. An element built here (a fresh string)
                 * is released once its cell holds its own reference. */
                int fresh_elem = 0;
                for (int i = 0; i < expr->child_count; i++)
                    if (is_heap_string_expr(gen, expr->children[i])) fresh_elem = 1;
                if (expr->child_count >= 2 || fresh_elem) {
                    int id = g_seq_lit_counter++;
                    TempSeq sq;
                    seq_open(gen, &sq);
                    for (int i = 0; i < expr->child_count; i++) {
                        seq_let_named(gen, &sq, "const char*", cg_internf("_ae_sqe%d_%d", id, i));
                        fprintf(gen->output, "(const char*)(");
                        generate_expression(gen, expr->children[i]);
                        fprintf(gen->output, ")");
                        seq_next(gen, &sq);
                    }
                    const char* sqa = cg_internf("_ae_sqa%d", id);
                    const char* sqn = cg_internf("_ae_sqn%d", id);
                    seq_let_named(gen, &sq, "StringSeq*", sqa);
                    fprintf(gen->output, "string_seq_empty()");
                    for (int i = expr->child_count - 1; i >= 0; i--) {
                        seq_next(gen, &sq);
                        if (i == expr->child_count - 1) seq_let_named(gen, &sq, "StringSeq*", sqn);
                        else fprintf(gen->output, "%s = ", sqn);
                        fprintf(gen->output, "string_seq_cons(_ae_sqe%d_%d, %s)", id, i, sqa);
                        seq_next(gen, &sq);
                        fprintf(gen->output, "string_seq_free(%s)", sqa);
                        seq_next(gen, &sq);
                        fprintf(gen->output, "%s = %s", sqa, sqn);
                    }
                    for (int i = 0; i < expr->child_count; i++) {
                        if (!is_heap_string_expr(gen, expr->children[i])) continue;
                        seq_next(gen, &sq);
                        fprintf(gen->output, "aether_heap_str_free(_ae_sqe%d_%d)", id, i);
                    }
                    seq_next(gen, &sq);
                    fprintf(gen->output, "%s", sqa);
                    seq_close(gen, &sq);
                    break;
                }
                /* 0 or 1 element, borrowed: nothing to drop. */
                for (int i = 0; i < expr->child_count; i++) {
                    fprintf(gen->output, "string_seq_cons(");
                    generate_expression(gen, expr->children[i]);
                    fprintf(gen->output, ", ");
                }
                fprintf(gen->output, "string_seq_empty()");
                for (int i = 0; i < expr->child_count; i++) {
                    fprintf(gen->output, ")");
                }
                break;
            }
            fprintf(gen->output, "{");
            for (int i = 0; i < expr->child_count; i++) {
                if (i > 0) fprintf(gen->output, ", ");
                /* #2525: an element that views a struct owned elsewhere is
                 * taken (copied, or moved out of a local on its last use),
                 * as a struct field init is, so the array's elements are
                 * values of their own. */
                ASTNode* el = expr->children[i];
                /* #3071: in an array of a sum, a variant is wrapped as it. */
                Type* at = expr->node_type;
                if (at && at->kind == TYPE_ARRAY && emit_sum_element(gen, el, at->element_type))
                    continue;
                /* In an array of optionals (`int?[]`), a bare value or
                 * `none` is wrapped as the optional, as in a tuple's slot. */
                if (at && at->kind == TYPE_ARRAY && at->element_type &&
                    at->element_type->kind == TYPE_OPTIONAL &&
                    needs_optional_coerce(el, at->element_type)) {
                    emit_optional_coerced(gen, el, at->element_type);
                    continue;
                }
                const char* el_struct = struct_owning_strings(gen, el ? el->node_type : NULL);
                if (el_struct && struct_take_shape(el)) emit_struct_take(gen, el, el_struct, NULL);
                else if (at && at->kind == TYPE_ARRAY && emit_float_to_int(gen, el, at->element_type)) {
                    /* #3524: a float element of an integer array saturates. */
                }
                else generate_expression(gen, el);
            }
            fprintf(gen->output, "}");
            break;

        case AST_STRUCT_LITERAL: {
            /* R2: each field owns what it holds, so it takes its value: a
             * string as a store takes it (moved when fresh or a local's last
             * use, retained otherwise), a struct, closure or composite as
             * its own take does. A header-defined struct (`extern struct ...
             * @c_import`) owns nothing: its string fields are C's `const
             * char*`, the payload, and its literal is spelled `(struct
             * Name){...}` because the header need not typedef the tag. */
            int c_imported = aether_is_c_import_struct(expr->value);
            int owned_literal = g_owned_literal == expr;
            /* #2688: a fixed-size array field given another array is filled
             * once the literal is built (emit_struct_literal_array_field). */
            int any_array_field = 0;
            for (int i = 0; i < expr->child_count; i++) {
                ASTNode* fi = expr->children[i];
                if (fi && fi->type == AST_ASSIGNMENT &&
                    struct_literal_field_takes_array(gen, expr->value, fi)) any_array_field = 1;
            }
            TempSeq sl;
            const char* slit = NULL;
            if (any_array_field) {
                static int slit_seq = 0;
                seq_open(gen, &sl);
                slit = cg_internf("_ae_slit%d", slit_seq++);
                seq_let_named(gen, &sl, c_imported ? cg_internf("%s %s", aether_c_tag(expr->value),
                                                                expr->value)
                                                   : expr->value, slit);
            }
            if (c_imported) fprintf(gen->output, "(%s %s){", aether_c_tag(expr->value), expr->value);
            else fprintf(gen->output, "(%s){", expr->value);
            int emitted = 0;
            for (int i = 0; i < expr->child_count; i++) {
                ASTNode* field_init = expr->children[i];
                if (!field_init || field_init->type != AST_ASSIGNMENT) continue;
                if (emitted > 0) fprintf(gen->output, ", ");
                fprintf(gen->output, ".%s = ", field_init->value);
                emitted++;
                if (field_init->child_count == 0) continue;
                ASTNode* fv = field_init->children[0];
                Type* fdecl = c_imported ? NULL
                              : struct_literal_field_type(gen, expr->value, field_init->value);
                if (c_imported) {
                    /* As in the field store: C's field is given a reference
                     * of its own (R4), recorded for string.release_kept
                     * (#3567), and NULL stays NULL. */
                    if (fv && fv->node_type && fv->node_type->kind == TYPE_STRING) {
                        emit_c_import_string_give(gen, fv);
                    } else {
                        generate_expression(gen, fv);
                    }
                    continue;
                }
                /* #2820: an optional field takes its value as an optional
                 * binding does, a bare value wrapped and `none` the empty
                 * one; an owning optional, tuple or sum field takes it as
                 * its local does (#2921, #3005). */
                if (own_value_composite(gen, fdecl)) {
                    emit_composite_take(gen, fv, fdecl);
                } else if (fdecl && fdecl->kind == TYPE_OPTIONAL) {
                    emit_optional_coerced(gen, fv, fdecl);
                } else if (fdecl && fdecl->kind == TYPE_SUM && needs_sum_coerce(fv, fdecl)) {
                    /* #2985: a sum field takes a variant wrapped into the
                     * sum, as a binding of the sum does. */
                    emit_sum_coerced(gen, fv, fdecl);
                } else if (fdecl && fdecl->kind == TYPE_STRING && fv && fv->node_type &&
                           fv->node_type->kind == TYPE_STRING) {
                    emit_string_take_owned(gen, fv, 0);
                } else if (emit_float_to_int(gen, fv, fdecl)) {
                    /* #3524: a float into an integer field saturates. */
                } else if (struct_literal_field_takes_array(gen, expr->value, field_init)) {
                    fprintf(gen->output, "{0}");   /* #2688: filled below */
                } else if (fdecl && fdecl->kind == TYPE_PTR && fn_value_into_ptr(gen, fv)) {
                    /* #2890: a `ptr` field takes a closure boxed, as `h.p = f`
                     * does, and a bare function as its address. */
                    emit_closure_into_ptr(gen, fv);
                } else if (fv && fv->type == AST_ARRAY_LITERAL && fdecl &&
                           fdecl->kind == TYPE_ARRAY && own_type_owns(gen, fdecl->element_type) &&
                           (fdecl->element_type->kind == TYPE_STRING ||
                            (fdecl->element_type->kind == TYPE_FUNCTION &&
                             !fdecl->element_type->is_fnptr))) {
                    /* #2528: a `string[N]` / `fn[N]` field owns every element:
                     * a literal's elements are copied or taken. */
                    emit_owned_array_literal(gen, fv, fdecl->element_type->kind == TYPE_STRING ? 1 : 2);
                } else if (struct_owning_strings(gen, fv ? fv->node_type : NULL) &&
                           (struct_take_shape(fv) || owned_literal)) {
                    /* #2497: a struct field held by value takes the struct. */
                    emit_struct_take(gen, fv, struct_owning_strings(gen, fv->node_type), NULL);
                } else if ((fdecl && fdecl->kind == TYPE_FUNCTION && !fdecl->is_fnptr) ||
                           (fv && fv->node_type && fv->node_type->kind == TYPE_FUNCTION &&
                            !fv->node_type->is_fnptr)) {
                    /* #2525: a closure field holds a reference of its own. */
                    emit_closure_take(gen, fv);
                } else if (is_string_seq_ptr_type(fdecl)) {
                    emit_composite_take(gen, fv, fdecl);   /* #2921 */
                } else {
                    generate_expression(gen, fv);
                }
            }
            /* #2799: `T {}` is a zeroed T. `{}` is GNU C (C23 at last); ISO
             * C's spelling is `{0}`, which GCC would warn about for a
             * struct with no fields, so each compiler gets its own. */
            if (emitted == 0) fprintf(gen->output, "_AE_ZERO_INIT");
            fprintf(gen->output, "}");
            if (any_array_field) {
                for (int i = 0; i < expr->child_count; i++) {
                    ASTNode* fi = expr->children[i];
                    if (fi && fi->type == AST_ASSIGNMENT &&
                        struct_literal_field_takes_array(gen, expr->value, fi)) {
                        seq_next(gen, &sl);
                        emit_struct_literal_array_field(gen, expr->value, fi, slit);
                    }
                }
                seq_next(gen, &sl);
                fprintf(gen->output, "%s", slit);
                seq_close(gen, &sl);
            }
            break;
        }

        case AST_ARRAY_ACCESS:
            if (expr->child_count >= 2) {
                /* #1380: a string may be a char* or an AetherString*; index the payload. */
                ASTNode* base = expr->children[0];
                if (base && type_is_slice(base->node_type)) {
                    /* #1286: bounds-checked element access on a slice. The
                     * helper returns the element's address, so the result
                     * stays an lvalue and the slice is evaluated once.
                     * #3025: a store target (`s[i] = v`, `+=`, `++`) goes
                     * through aether_slice_at_w, which refuses a read-only
                     * view; a read is checked as it was. */
                    const char* elem = slice_elem_c_type(base->node_type);
                    /* #3029: in a function's view body its slice parameters
                     * are unbounded views, tested once at entry: the element's
                     * address with no test of the sentinel or a bound (a
                     * store still refuses a read-only view). */
                    int view = 0;
                    if (gen->slice_view_count > 0 && base->type == AST_IDENTIFIER && base->value) {
                        for (int k = 0; k < gen->slice_view_count; k++)
                            if (strcmp(gen->slice_view_names[k], base->value) == 0) view = 1;
                    }
                    int proven = codegen_index_proven(gen, expr);
                    if (gen->bounds_report) {
                        int raw = base->type == AST_PTR_AS_ARRAY_CAST || expr_is_c_view_of_slice(gen, base);
                        record_bounds(gen, expr, gen->generating_lvalue ? "slice write" : "slice read",
                                      proven ? BOUNDS_ELIDED : view ? BOUNDS_VIEW : raw ? BOUNDS_RAW : BOUNDS_KEPT);
                    }
                    if (view || proven) {
                        fprintf(gen->output, "(*(%s*)aether_slice_view_at%s(", elem,
                                gen->generating_lvalue ? "_w" : "");
                        int saved = gen->generating_lvalue;
                        gen->generating_lvalue = 0;
                        emit_view_checked(gen, base, proven, expr);
                        fprintf(gen->output, ", (int64_t)(");
                        generate_read(gen, expr->children[1]);
                        gen->generating_lvalue = saved;
                        fprintf(gen->output, "), sizeof(%s)", elem);
                        if (gen->generating_lvalue) {
                            fprintf(gen->output, ", ");
                            emit_slice_diag_file(gen, expr);
                            fprintf(gen->output, ", %d", expr->line);
                        }
                        fprintf(gen->output, "))");
                        break;
                    }
                    fprintf(gen->output, "(*(%s*)aether_slice_at%s(", elem,
                            gen->generating_lvalue ? "_w" : "");
                    /* The base is READ even when `s[i]` is a store target,
                     * so an extern-struct field there still becomes a view. */
                    int saved_lvalue = gen->generating_lvalue;
                    gen->generating_lvalue = 0;
                    emit_view_checked(gen, base, proven, expr);
                    gen->generating_lvalue = saved_lvalue;
                    fprintf(gen->output, ", (int64_t)(");
                    generate_read(gen, expr->children[1]);
                    fprintf(gen->output, "), sizeof(%s), ", elem);
                    emit_slice_diag_file(gen, expr);
                    fprintf(gen->output, ", %d))", expr->line);
                    break;
                }
                int str_base = base && base->node_type &&
                               base->node_type->kind == TYPE_STRING;
                /* #3479: a read of a string's byte, checked and unsigned
                 * (a store through `s[i]` is refused by the checker). */
                if (str_base && !gen->generating_lvalue) {
                    record_bounds(gen, expr, "string read", BOUNDS_KEPT);
                    fprintf(gen->output, "_aether_str_at(");
                    generate_expression(gen, base);
                    fprintf(gen->output, ", (int64_t)(");
                    generate_read(gen, expr->children[1]);
                    fprintf(gen->output, "), ");
                    emit_slice_diag_file(gen, expr);
                    fprintf(gen->output, ", %d)", expr->line);
                    break;
                }
                /* #3113: an index into a fixed-size `T[N]` is checked
                 * against N, as a slice's is against its length: a local,
                 * a field, a parameter, an actor's state or a `const`
                 * table, read or stored, `+=` and `++` alike, the index
                 * evaluated once. A literal index the checker has seen in
                 * range needs no test. */
                int sized = base && type_is_sized_array(base->node_type) &&
                            !codegen_index_proven(gen, expr) &&
                            !index_literal_within(expr->children[1],
                                                  base->node_type->array_size);
                if (gen->bounds_report && base && type_is_sized_array(base->node_type)) {
                    int write = gen->generating_lvalue || gen->bounds_report->step_target == expr;
                    record_bounds(gen, expr, write ? "array write" : "array read",
                                  sized ? BOUNDS_KEPT : BOUNDS_ELIDED);
                }
                if (str_base) fprintf(gen->output, "_aether_safe_str(");
                /* `[10, 20, 30][i]`: a literal indexed in place is the
                 * statement's temporary, as one passed as an argument is,
                 * filled, owning what it holds and dropped when its block is
                 * done. C has no array value to index otherwise: the bare
                 * `{10, 20, 30}[i]` was refused. Where no temporary can be
                 * declared, one whose elements own nothing is a compound
                 * literal. */
                int lit_base = base && base->type == AST_ARRAY_LITERAL &&
                               !gen->generating_lvalue && type_is_sized_array(base->node_type);
                int compound = lit_base && !hoist_ready(gen) &&
                               !own_type_owns(gen, base->node_type);
                if (compound)
                    fprintf(gen->output, "((%s[%d])",
                            get_c_type(base->node_type->element_type),
                            base->node_type->array_size);
                if (!(lit_base && !compound && array_literal_arg_temp(gen, base)))
                    emit_ptr_checked(gen, base, NULL, expr);
                if (compound) fprintf(gen->output, ")");
                if (str_base) fprintf(gen->output, ")");
                fprintf(gen->output, "[");
                if (sized) fprintf(gen->output, "aether_array_index((int64_t)(");
                generate_read(gen, expr->children[1]);
                if (sized) {
                    fprintf(gen->output, "), %d, ", base->node_type->array_size);
                    emit_slice_diag_file(gen, expr);
                    fprintf(gen->output, ", %d)", expr->line);
                }
                fprintf(gen->output, "]");
            }
            break;
        
        case AST_SEND_FIRE_FORGET:
            if (expr->child_count >= 2) {
                ASTNode* target = expr->children[0];
                ASTNode* message = expr->children[1];
                /* #2974: try_send(ref, Msg { ... }) is the same send, made
                 * by scheduler_try_send (aether_try_send_message for a
                 * payload), never batched, its answer a string. Run ahead
                 * of its statement (is_control_value), its answer a
                 * temporary the statement reads; a statement expression
                 * where nothing can be declared ahead. */
                const char* try_var = NULL;
                int try_as_stmts = 0;
                if (expr->annotation && strcmp(expr->annotation, "try_send") == 0) {
                    static int try_send_seq = 0;
                    try_var = cg_internf("_ae_ts%d", try_send_seq++);
                    try_as_stmts = g_ctl_emitting == expr;
                    if (try_as_stmts) {
                        hoist_declare(gen, "const char*", try_var);
                        print_indent(gen);
                    } else {
                        fprintf(gen->output, "({ const char* %s = \"\"; ", try_var);
                    }
                }

                if (message && message->type == AST_MESSAGE_CONSTRUCTOR) {
                    MessageDef* msg_def = lookup_message(gen->message_registry, message->value);
                    if (msg_def) {
                        const char* single_int = get_single_int_field(msg_def);
                        /* A message with no fields carries nothing: it goes
                         * as a one-int one does, with no payload to allocate
                         * (its handler reads none). */
                        int no_fields = msg_def->fields == NULL;
                        /* #3847: a send that boxes a closure into its `ptr`
                         * field sends the message whole (still in the
                         * message's own bytes, #3534), where the box is
                         * marked for the message's release: a bare payload
                         * has no release, and a dropped one leaked the box. */
                        if ((single_int || no_fields) && !message_literal_boxes(gen, message, msg_def)) {
                            /* Single-field inline: value stored in payload_int
                             * (no malloc). The target is read first, as on the
                             * heap path below (#3827). */
                            fprintf(gen->output, "{ void* _ae_to = ");
                            emit_send_target_value(gen, target);
                            fprintf(gen->output, "; Message _ae_imsg = {%d, 0, ", msg_def->message_id);
                            if (no_fields) fprintf(gen->output, "0");
                            for (int i = 0; i < message->child_count; i++) {
                                ASTNode* field_init = message->children[i];
                                if (field_init && field_init->type == AST_FIELD_INIT && field_init->child_count > 0) {
                                    int fk = msg_def->fields ? msg_def->fields->type_kind : TYPE_INT;
                                    ASTNode* val = field_init->children[0];
                                    int is_actor_ref = val->node_type && val->node_type->kind == TYPE_ACTOR_REF;
                                    if (is_actor_ref || fk == TYPE_INT64 || fk == TYPE_PTR || fk == TYPE_ACTOR_REF)
                                        fprintf(gen->output, "(intptr_t)");
                                    /* #2890: a bare function into a `ptr`
                                     * field is its address (a closure is
                                     * boxed, and goes below, #3847). */
                                    if (!(fk == TYPE_PTR && emit_closure_into_ptr(gen, val)))
                                        generate_expression(gen, val);
                                    break;
                                }
                            }
                            /* The payload takes nothing: no release. */
                            fprintf(gen->output, ", NULL, {NULL, 0, 0}}; ");

                            if (try_var) {
                                fprintf(gen->output, "%s = scheduler_try_send(", try_var);
                                emit_send_target_read(gen, "_ae_to", target, "send");
                                fprintf(gen->output, ", _ae_imsg); }");
                            } else if (gen->in_main_loop) {
                                fprintf(gen->output, "scheduler_send_batch_add(");
                                emit_send_target_read(gen, "_ae_to", target, "send");
                                fprintf(gen->output, ", _ae_imsg); }");
                            } else if (gen->current_actor == NULL) {
                                fprintf(gen->output, "scheduler_send_remote(");
                                emit_send_target_read(gen, "_ae_to", target, "send");
                                fprintf(gen->output, ", _ae_imsg, aether_core_id_get()); }");
                            } else {
                                fprintf(gen->output, "ActorBase* _ae_send_target = ");
                                emit_send_target_read(gen, "_ae_to", target, "send");
                                fprintf(gen->output, "; ");
                                fprintf(gen->output, "{ int _ae_cid = aether_core_id_get(); if (_ae_cid >= 0 && _ae_cid == _ae_send_target->assigned_core) { ");
                                fprintf(gen->output, "scheduler_send_local(_ae_send_target, _ae_imsg); } else { ");
                                fprintf(gen->output, "scheduler_send_remote(_ae_send_target, _ae_imsg, _ae_cid); } } }");
                            }
                        } else {
                            // Heap-allocated path (2+ fields or non-scalar types).
                            // Hoist any array literals to static locals first so
                            // their storage outlives the send-expression block.
                            fprintf(gen->output, "{ ");
                            /* The target first, in source order, before the
                             * message takes anything (#3827, #3847): a target
                             * can panic (an index past a fixed array's end, a
                             * call), and a panic there once found the fields
                             * taken (a string copied, a received string moved
                             * out of its message, the rest published) and left
                             * them to no one. Evaluated here, its panic leaves
                             * every field where it was, and the place a move
                             * would have emptied still holds its string for
                             * the arm's release. */
                            fprintf(gen->output, "void* _ae_to = ");
                            emit_send_target_value(gen, target);
                            fprintf(gen->output, "; ");
                            fprintf(gen->output, "%s _ae_msg = { ._message_id = %d",
                                    message->value, msg_def->message_id);
                            emit_message_field_inits(gen, message, msg_def, 0);
                            fprintf(gen->output, " }; ");
                            emit_message_array_fills(gen, message, "_ae_msg", NULL);
                            /* Deep-copy heap-string fields (#466).
                             * The shallow `_msg.text = original_ptr`
                             * assignment leaves the receiver pointing
                             * at the sender's heap; the sender's
                             * defer-free / reassign-wrapper would
                             * dangle the receiver's pointer. Re-stamp
                             * each string field with a refcounted
                             * AetherString clone via string_new_with_
                             * length, sized from the source's
                             * length-aware header so binary content
                             * with embedded NULs round-trips intact.
                             * The receiver's _aether_msg_release_<Msg>
                             * call (emitted at the receive-handler
                             * dispatch) string_releases the clone
                             * when the message is consumed. */
                            int has_str = 0, moves = 0;
                            for (MessageFieldDef* f = msg_def->fields; f; f = f->next) {
                                if (f->type_kind != TYPE_STRING) continue;
                                has_str = 1;
                                if (!try_var &&
                                    message_binding_move_place(gen, message_field_init_expr(message, f->name)))
                                    moves = 1;
                            }
                            if (has_str) {
                                /* Prototypes (string_new_with_length,
                                 * aether_string_data, aether_string_
                                 * length) are emitted once in the
                                 * codegen prologue (codegen.c) — no
                                 * per-call-site re-declaration. */
                                for (MessageFieldDef* f = msg_def->fields; f; f = f->next) {
                                    if (f->type_kind != TYPE_STRING) continue;
                                    ASTNode* init = message_field_init_expr(message, f->name);
                                    const char* place = moves ? message_binding_move_place(gen, init) : NULL;
                                    if (place)
                                        fprintf(gen->output, "_ae_msg.%s = _aether_msg_str(%s, 1); %s = NULL; ",
                                                f->name, place, place);
                                    else
                                        emit_message_string_copy(gen, cg_internf("_ae_msg.%s", f->name), init);
                                }
                            }
                            emit_message_publishes(gen, message, "_ae_msg", NULL, 0);
                            /* #3847: the message owns its fields from here
                             * (a string copied, a fresh one or a received
                             * one moved in, #3827, a closure boxed and
                             * marked). The target was read
                             * before any of them was taken, but a null one
                             * is found only now, and is a panic (#3172),
                             * try_send's too: what the message took is given
                             * back first (message_take_releases), or that
                             * panic left it to no one. */
                            emit_null_target_releases(gen, message, "_ae_msg", "_ae_to");
                            /* #3117: in a batched loop every send joins the
                             * batch, so a payload message keeps its place
                             * among the loop's one-int ones. */
                            if (try_var)
                                fprintf(gen->output, "%s = aether_try_send_message(", try_var);
                            else
                                fprintf(gen->output, gen->in_main_loop ? "aether_send_message_batch("
                                                                       : "aether_send_message(");
                            emit_send_target_read(gen, "_ae_to", target, "send");
                            fprintf(gen->output, ", &_ae_msg, sizeof(%s)); }", message->value);
                        }
                    } else {
                        fprintf(gen->output, "/* ERROR: unknown message type %s */", message->value ? message->value : "<?>");
                    }
                }
                if (try_var && try_as_stmts) {
                    fprintf(gen->output, "\n");
                    ctl_bind(expr, try_var);
                } else if (try_var) {
                    fprintf(gen->output, " %s; })", try_var);
                }
            }
            break;

        case AST_SEND_ASK:
            if (expr->child_count >= 2) {
                ASTNode* target = expr->children[0];
                ASTNode* message = expr->children[1];
                /* #3151: where `v, err = actor ? Msg {}` wants this ask's
                 * status, as `&var`; an ask inside the message's fields is
                 * not this one. */
                int in_status_pair = gen->ask_status_var != NULL;
                const char* ask_status = gen->ask_status_var
                    ? cg_internf("&%s", gen->ask_status_var) : "NULL";
                gen->ask_status_var = NULL;
                
                if (message && message->type == AST_MESSAGE_CONSTRUCTOR) {
                    MessageDef* msg_def = lookup_message(gen->message_registry, message->value);
                    if (msg_def) {
                        /* The type the ask reads, the checker's (#4295):
                         * the asked actor's reply, whole or as the first of
                         * the status pair (#3151). It travels in the C type
                         * reply_slot_c_type gives the replier too (#3963),
                         * `int` where no reply was found; a missing reply is
                         * that type zeroed. */
                        Type* reply_type = expr->node_type;
                        if (in_status_pair && reply_type && reply_type->kind == TYPE_TUPLE &&
                            reply_type->tuple_count == 2)
                            reply_type = reply_type->tuple_types[0];
                        if (!reply_type || reply_type->kind == TYPE_UNKNOWN) {
                            AetherAsked anyone = { NULL, NULL };
                            reply_type = aether_reply_type(gen->program, anyone, message->value, NULL, NULL);
                        }
                        const char* c_type = reply_slot_c_type(
                            reply_type ? (int)reply_type->kind : TYPE_INT, reply_type, NULL);
                        const char* kind = reply_kind_c(reply_type, c_type, NULL);

                        int timeout_ms = ask_timeout_ms(expr);

                        /* The target first, in source order, before the
                         * request takes anything, as a send reads it
                         * (#3827): a target can panic (an index past a
                         * fixed array's end, a call), and a panic there
                         * once found the request's strings copied and its
                         * shared fields published, and left them to no
                         * one. A null target is found once the fields are
                         * taken, and what the request took is given back
                         * before that panic (#3847, message_take_releases),
                         * on both paths. */
                        int ask_takes = message_take_releases(gen, message, "_ae_msg", 0);

                        // Emit the ask expression with GCC/MSVC guards
                        fprintf(gen->output, "\n#if AETHER_GCC_COMPAT\n");
                        // GCC/Clang: statement expression
                        fprintf(gen->output, "({ void* _ae_ask_to = ");
                        emit_send_target_value(gen, target);
                        fprintf(gen->output, "; %s _ae_msg = { ._message_id = %d",
                                message->value, msg_def->message_id);

                        emit_message_field_inits(gen, message, msg_def, 0);
                        fprintf(gen->output, " }; ");
                        emit_message_array_fills(gen, message, "_ae_msg", NULL);

                        /* Deep-copy heap-string request-message fields
                         * (#466). Same shape as the AST_SEND_FIRE_
                         * FORGET path — the request message carries
                         * the sender's local heap-string pointers
                         * into the receiver's mailbox; without deep-
                         * copy the sender's defer-free dangles the
                         * receiver's references. */
                        for (MessageFieldDef* f = msg_def->fields; f; f = f->next) {
                            if (f->type_kind == TYPE_STRING) {
                                emit_message_string_copy(gen,
                                    cg_internf("_ae_msg.%s", f->name),
                                    message_field_init_expr(message, f->name));
                            }
                        }
                        emit_message_publishes(gen, message, "_ae_msg", NULL, 0);
                        emit_null_target_releases(gen, message, "_ae_msg", "_ae_ask_to");

                        /* The runtime puts the value there, the asker's now,
                         * and gives back the rest of the reply (#2528). */
                        fprintf(gen->output, "%s _ae_ask_val = {0}; (void)scheduler_ask_value(", c_type);
                        emit_send_target_read(gen, "_ae_ask_to", target, "ask");
                        fprintf(gen->output, ", &_ae_msg, sizeof(%s), %d, %s, %s, (void*)&_ae_ask_val, "
                                             "sizeof(_ae_ask_val)); _ae_ask_val; })",
                                message->value, timeout_ms, ask_status, kind);

                        fprintf(gen->output, "\n#else\n");
                        /* MSVC: the value goes into a zeroed compound literal
                         * of its type (block lifetime), which the call
                         * returns, read here as that type: the same value and
                         * the same release as the GCC path (#2528). The parts
                         * run in order, in a
                         * sequence (the helper's arguments would run in any
                         * order): the target, then the request, then the
                         * request's release when the target is null. */
                        gen->ask_temp_counter++;
                        TempSeq s;
                        seq_open_ordered(gen, &s, 1);
                        const char* to = seq_let(gen, &s, "void*", "_ae_at");
                        emit_send_target_value(gen, target);
                        /* Its strings are copies of its own, made in the
                         * literal (#466): no statement follows it here. */
                        const char* mv = NULL;
                        if (ask_takes || message_has_array_fields(gen, message) ||
                            message_needs_publish(gen, message)) {
                            /* Its arrays are filled and its shared fields
                             * published once it exists, and a null target
                             * releases it, so the message is a temporary,
                             * not a literal. */
                            seq_next(gen, &s);
                            mv = seq_let(gen, &s, message->value, "_ae_am");
                            fprintf(gen->output, "(%s){ ._message_id = %d", message->value,
                                    msg_def->message_id);
                            emit_message_field_inits(gen, message, msg_def, 1);
                            fprintf(gen->output, " }");
                            emit_message_array_fills(gen, message, mv, &s);
                            emit_message_publishes(gen, message, mv, &s, 0);
                            if (ask_takes) {
                                seq_next(gen, &s);
                                fprintf(gen->output, "(%s ? (void)0 : (void)(", to);
                                message_take_releases(gen, message, mv, 1);
                                fprintf(gen->output, "))");
                            }
                        }
                        seq_next(gen, &s);
                        fprintf(gen->output, "(*(%s*)scheduler_ask_value(", c_type);
                        emit_send_target_read(gen, to, target, "ask");
                        if (mv) {
                            fprintf(gen->output, ", &%s", mv);
                        } else {
                            fprintf(gen->output, ", &(%s){ ._message_id = %d",
                                    message->value, msg_def->message_id);
                            emit_message_field_inits(gen, message, msg_def, 1);
                            fprintf(gen->output, " }");
                        }
                        fprintf(gen->output, ", sizeof(%s), %d, %s, %s, (void*)&(%s){0}, sizeof(%s)))",
                                message->value, timeout_ms, ask_status, kind, c_type, c_type);
                        seq_close(gen, &s);
                        fprintf(gen->output, "\n#endif\n");
                    } else {
                        fprintf(gen->output, "/* ERROR: unknown message type %s */", message->value ? message->value : "<?>");
                    }
                }
            }
            break;

        case AST_QUOTE: {
            /* docs/quote.md: build the tree, handing the builder each
             * captured variable's cell (the raw pointer, not its value). */
            QuoteInfo* q = quote_of(expr);
            if (!q) {
                fprintf(gen->output, "((void*)0)");
                break;
            }
            fprintf(gen->output, "_quote_build_%s(", expr->value);
            if (q->ncaps == 0) {
                fprintf(gen->output, "NULL");
            } else {
                fprintf(gen->output, "(void*[]){ ");
                for (int k = 0; k < q->ncaps; k++) {
                    /* The capture list was made before mangle_value_idents_in
                     * renamed the tree, so a global's name is given the C
                     * spelling its declaration has (`var sun` is `ae_sun`). A
                     * local's cell is found by the name as written. */
                    ASTNode* id = create_ast_node(AST_IDENTIFIER,
                                                  q->caps[k].global
                                                      ? mangled_value_name(gen->program, q->caps[k].name)
                                                      : q->caps[k].name,
                                                  expr->line, expr->column);
                    codegen_own_node(gen, id);
                    if (k) fprintf(gen->output, ", ");
                    if (q->caps[k].global) {
                        /* A global's cell is the global itself. */
                        fprintf(gen->output, "(void*)&(");
                        generate_expression(gen, id);
                        fprintf(gen->output, ")");
                        continue;
                    }
                    id->annotation = strdup("raw_promoted");
                    fprintf(gen->output, "(void*)");
                    generate_expression(gen, id);
                }
                fprintf(gen->output, " }");
            }
            fprintf(gen->output, ")");
            break;
        }
        case AST_CLOSURE: {
            // Emit inline closure construction
            // The closure's value field was set to its ID by discover_closures
            int id = expr->value ? atoi(expr->value) : 0;
            int cap_count = 0;
            char** captures = NULL;
            const char* cl_parent_func = NULL;
            // Find this closure's info
            for (int ci = 0; ci < gen->closure_count; ci++) {
                if (gen->closures[ci].id == id) {
                    cap_count = gen->closures[ci].capture_count;
                    captures = gen->closures[ci].captures;
                    cl_parent_func = gen->closures[ci].parent_func;
                    break;
                }
            }
            if (cap_count == 0) {
                // Zero-capture closure: NULL env is safe
                fprintf(gen->output, "(_AeClosure){ .fn = (void(*)(void))_closure_fn_%d, .env = NULL }",
                        id);
            } else {
                // Heap-allocate the environment (portable, no use-after-free)
                fprintf(gen->output, "\n#if AETHER_GCC_COMPAT\n");
                codegen_force_line(gen, expr);
                fprintf(gen->output, "({ _closure_env_%d* _ae_ce = (_closure_env_%d*)_aether_alloc(sizeof(_closure_env_%d), 0, \"out of memory allocating a closure environment\"); _ae_ce->_ae_dtor = _closure_env_%d_free; atomic_init(&_ae_ce->_ae_refs, 1); ", id, id, id, id);
                for (int i = 0; i < cap_count; i++) {
                    const char* src = capture_source(gen, captures[i]);   /* #2890 */
                    if (capture_is_closure_value(gen, captures[i], cl_parent_func)) {
                        /* env owns a reference to the captured env (#2494) */
                        fprintf(gen->output, "_ae_ce->%s = %s; _aether_closure_env_retain(%s.env); ",
                                captures[i], src, src);
                    } else if (capture_owning_struct(gen, captures[i], cl_parent_func)) {
                        /* env owns a copy of the struct's strings (#2504), and
                         * what the copy holds is published */
                        fprintf(gen->output, "_ae_ce->%s = _aether_copy_%s(%s);", captures[i],
                                capture_owning_struct(gen, captures[i], cl_parent_func), src);
                        capture_publish(gen, captures[i], lookup_var_type(gen, captures[i], cl_parent_func));
                        fprintf(gen->output, " ");
                    } else if (capture_is_promoted(gen, captures[i], cl_parent_func)) {
                        /* env owns a reference to the shared cell (#2019) */
                        const char* cell = promoted_cell_pointer(lookup_var_c_type(gen, captures[i], cl_parent_func),
                                                                 NULL);
                        fprintf(gen->output, "_ae_ce->%s = (%s)_aether_cell_retain(%s); ",
                                captures[i], cell, src);
                    } else if (capture_is_retained_string(gen, captures[i], cl_parent_func)) {
                        /* env owns a reference — see aether_str_capture preamble */
                        const char* ctype = lookup_var_c_type(gen, captures[i], cl_parent_func);
                        fprintf(gen->output, "_ae_ce->%s = (%s)aether_str_capture(%s); ",
                                captures[i], ctype, src);
                    } else if (capture_sized_array_type(gen, captures[i], cl_parent_func)) {
                        /* #2464: an array does not assign; copy its elements. */
                        Type* sat = capture_sized_array_type(gen, captures[i], cl_parent_func);
                        emit_capture_array_copy(gen, captures[i], src, sat);
                        if (capture_composite_type(gen, captures[i], cl_parent_func))
                            capture_take(gen, captures[i], sat);
                        fprintf(gen->output, " ");
                    } else {
                        fprintf(gen->output, "_ae_ce->%s = %s;", captures[i], src);
                        Type* ct = capture_composite_type(gen, captures[i], cl_parent_func);
                        if (ct) capture_take(gen, captures[i], ct);
                        fprintf(gen->output, " ");
                    }
                }
                fprintf(gen->output, "(_AeClosure){ .fn = (void(*)(void))_closure_fn_%d, .env = _ae_ce }; })", id);
                fprintf(gen->output, "\n#else\n");
                codegen_force_line(gen, expr);
                /* Without statement expressions the env is built by
                 * `_aether_make_env_<id>`, and the value is a compound
                 * literal around it, as above. A constructor returning the
                 * `_AeClosure` itself made the closure a call returning a
                 * struct through a hidden slot, and a volatile local a `try`
                 * body writes, used as that slot, lost the store: gcc 16 at
                 * -O1 inlined the call and dropped it, so after the catch
                 * the local still held what it held before the `try`
                 * (#2889). */
                fprintf(gen->output, "(_AeClosure){ .fn = (void(*)(void))_closure_fn_%d, .env = _aether_make_env_%d(",
                        id, id);
                for (int i = 0; i < cap_count; i++) {
                    if (i > 0) fprintf(gen->output, ", ");
                    fprintf(gen->output, "%s", capture_source(gen, captures[i]));
                }
                fprintf(gen->output, ") }");
                fprintf(gen->output, "\n#endif\n");
                codegen_force_line(gen, expr);
            }
            break;
        }

        case AST_CLOSURE_PARAM:
            // Should not be generated directly
            break;

        default:
            for (int i = 0; i < expr->child_count; i++) {
                generate_expression(gen, expr->children[i]);
            }
            break;
    }
}

/* Emits `expr` bridged across the int <-> pointer boundary when `target`
 * and the expression's type sit on opposite sides of it; returns 0 and
 * emits nothing otherwise. Handles such as the injected `_builder`
 * (typed `ptr`, lowered to `void*`) flow into `int` slots and back, and a
 * bare conversion is rejected by GCC 14+/MinGW64 under default
 * -Werror=int-conversion. Used for call arguments and for returns (#2218:
 * `return _builder` from a builder declared `-> int`). See
 * builder-ctx-handle-void-ptr-int-conversion.md. */
int emit_int_ptr_bridged(CodeGenerator* gen, ASTNode* expr, TypeKind target) {
    if (!expr || !expr->node_type) return 0;
    TypeKind have = expr->node_type->kind;
    const char* cast = NULL;
    if (target == TYPE_PTR && (have == TYPE_INT || have == TYPE_BOOL)) {
        cast = "(void*)(intptr_t)(";
    } else if ((target == TYPE_INT || target == TYPE_BOOL) && have == TYPE_PTR) {
        cast = "(int)(intptr_t)(";
    }
    if (!cast) return 0;
    fprintf(gen->output, "%s", cast);
    generate_expression(gen, expr);
    fprintf(gen->output, ")");
    return 1;
}
