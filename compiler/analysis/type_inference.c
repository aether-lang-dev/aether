#include "type_inference.h"
#include "../aether_error.h"
#include "../aether_strmap.h"
#include "hoist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>

#define MAX_INFERENCE_ITERATIONS 100

/* `name` with each `.` as `_`, interned and as long as it is: the C name a
 * qualified call merges to (#3569). */
static const char* infer_dotted_as_c_name(const char* name) {
    size_t n = strlen(name);
    char* s = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i < n; i++) s[i] = name[i] == '.' ? '_' : name[i];
    s[n] = '\0';
    const char* r = aether_intern_n(s, n);
    free(s);
    return r;
}

// Create inference context
InferenceContext* create_inference_context(SymbolTable* table, const StrMap* module_vars) {
    InferenceContext* ctx = (InferenceContext*)malloc(sizeof(InferenceContext));
    ctx->constraints = NULL;
    ctx->constraint_count = 0;
    ctx->constraint_capacity = 0;
    ctx->symbols = table;
    ctx->iteration_count = 0;
    ctx->scope_owner = NULL;
    ctx->walk_id = 0;
    ctx->dsl_depth = 0;
    strmap_init(&ctx->hoist_joins);
    ctx->module_vars = module_vars;
    ctx->body_names = NULL;
    ctx->body_count = ctx->body_capacity = 0;
    ctx->body_id = ctx->next_body_id = 0;
    return ctx;
}

void free_inference_context(InferenceContext* ctx) {
    if (!ctx) return;

    for (int i = 0; i < strmap_count(&ctx->hoist_joins); i++)
        hoist_joins_free((HoistJoins*)strmap_value_at(&ctx->hoist_joins, i));
    strmap_free(&ctx->hoist_joins);
    free(ctx->body_names);

    for (int i = 0; i < ctx->constraint_count; i++) {
        if (ctx->constraints[i].required_type) {
            free_type(ctx->constraints[i].required_type);
        }
    }
    
    if (ctx->constraints) {
        free(ctx->constraints);
    }
    
    free(ctx);
}

// Add constraint
void add_constraint(InferenceContext* ctx, ASTNode* node, Type* type, const char* reason) {
    if (!ctx || !node || !type) return;
    
    // Grow array if needed
    if (ctx->constraint_count >= ctx->constraint_capacity) {
        int new_capacity = ctx->constraint_capacity == 0 ? 16 : ctx->constraint_capacity * 2;
        TypeConstraint* new_constraints = (TypeConstraint*)realloc(ctx->constraints, 
                                                     new_capacity * sizeof(TypeConstraint));
        if (!new_constraints) return;
        ctx->constraints = new_constraints;
        ctx->constraint_capacity = new_capacity;
    }
    
    TypeConstraint* constraint = &ctx->constraints[ctx->constraint_count++];
    constraint->node = node;
    constraint->required_type = clone_type(type);
    constraint->reason = reason;
    constraint->line = node->line;
    constraint->column = node->column;
    constraint->resolved = 0;
}

// Check if type needs inference
int is_type_inferrable(Type* type) {
    return type && type->kind == TYPE_UNKNOWN;
}

// Pick the narrowest integer kind that can hold a parsed magnitude.
// signed_input=1 means the source literal was a plain decimal that the
// caller would interpret as signed; signed_input=0 means hex/oct/bin
// which Aether treats as bit patterns (a 0xFFFF...FFFF literal is the
// caller's u64 max, not -1).
static TypeKind pick_integer_kind(unsigned long long magnitude, int signed_input) {
    if (signed_input) {
        if (magnitude <= (unsigned long long)INT_MAX) return TYPE_INT;
        if (magnitude <= (unsigned long long)LLONG_MAX) return TYPE_INT64;
        return TYPE_UINT64;
    }
    if (magnitude <= (unsigned long long)INT_MAX) return TYPE_INT;
    if (magnitude <= (unsigned long long)LLONG_MAX) return TYPE_INT64;
    return TYPE_UINT64;
}

static int duration_unit_ns(const char* unit, long long* out) {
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

static int is_duration_literal_text(const char* value) {
    if (!value || !isdigit((unsigned char)value[0])) return 0;
    const char* p = value;
    int saw_unit = 0;
    while (*p) {
        int saw_digit = 0;
        while (isdigit((unsigned char)*p) || *p == '.') {
            if (isdigit((unsigned char)*p)) saw_digit = 1;
            p++;
        }
        if (!saw_digit) return 0;
        char unit[3] = {0, 0, 0};
        if ((p[0] == 'n' || p[0] == 'u' || p[0] == 'm') && p[1] == 's') {
            unit[0] = p[0]; unit[1] = p[1]; p += 2;
        } else if (*p == 's' || *p == 'm' || *p == 'h' || *p == 'd') {
            unit[0] = *p; p++;
        } else {
            return 0;
        }
        long long ns = 0;
        if (!duration_unit_ns(unit, &ns)) return 0;
        saw_unit = 1;
    }
    return saw_unit;
}

// Infer type from literal value
Type* infer_from_literal(const char* value) {
    if (!value) return create_type(TYPE_UNKNOWN);

    if (is_duration_literal_text(value)) {
        return create_type(TYPE_DURATION);
    }

    // Prefixed forms (0x / 0o / 0b) are pure-integer bit patterns.
    // Pick the narrowest integer kind that holds the value so that
    // e.g. 0xB5026F5AA96619E9 doesn't silently truncate to TYPE_INT
    // and then to int32 in the emitted C.
    if (value[0] == '0' && value[1] && value[2]) {
        int base = 0;
        const char* digits = NULL;
        if (value[1] == 'x' || value[1] == 'X') { base = 16; digits = value; }
        else if (value[1] == 'o' || value[1] == 'O') { base = 8;  digits = value + 2; }
        else if (value[1] == 'b' || value[1] == 'B') { base = 2;  digits = value + 2; }
        if (base != 0) {
            errno = 0;
            unsigned long long mag = strtoull(digits, NULL, base);
            if (errno != 0) {
                /* Out-of-range literal — fall through to the digit
                 * loop, which will classify it as not-a-number and
                 * leave the typechecker to surface a diagnostic. */
            } else {
                return create_type(pick_integer_kind(mag, 0));
            }
        }
    }

    // Check if it's a number. Start is_number = 0 so the empty
    // buffer doesn't decay to TYPE_INT — require at least one
    // digit to flip it on. See bug #2 in
    // tests/integration/multi_return_destructure_chain/ for the cluster.
    int is_float = 0;
    int is_number = 0;

    for (const char* p = value; *p; p++) {
        if (*p == '.') {
            is_float = 1;
        } else if (*p == 'e' || *p == 'E') {
            /* An exponent makes it a float, and it has to be recognised here
             * or `1e30` is not classified as a number at all: the letter fell
             * to the `else` below, which clears is_number and breaks (#1954).
             * Prefixed 0x / 0o / 0b literals return before this loop, so the
             * `E` in `0x1E` never reaches it. */
            is_float = 1;
        } else if (isdigit((unsigned char)*p)) {
            is_number = 1;
        } else if (*p != '-' && *p != '+') {
            is_number = 0;
            break;
        }
    }

    if (is_number) {
        if (is_float) return create_type(TYPE_FLOAT);
        /* A plain decimal literal that exceeds INT_MAX would otherwise
         * be stamped TYPE_INT and silently truncate in codegen. Reparse
         * with strtoull (handles optional leading +/-) and pick the
         * narrowest integer kind that holds it. */
        errno = 0;
        const char* p = value;
        int negative = 0;
        if (*p == '-') { negative = 1; p++; }
        else if (*p == '+') { p++; }
        unsigned long long mag = strtoull(p, NULL, 10);
        if (errno != 0) {
            return create_type(TYPE_INT64);
        }
        TypeKind kind = pick_integer_kind(mag, 1);
        /* A negative value larger in magnitude than INT_MAX still fits
         * in int64; never widen a negative-decimal to UINT64. */
        if (negative && kind == TYPE_UINT64) kind = TYPE_INT64;
        return create_type(kind);
    }
    
    // Check if it's a string literal (starts with quote)
    if (value[0] == '"' || value[0] == '\'') {
        return create_type(TYPE_STRING);
    }
    
    // Check for boolean
    if (strcmp(value, "true") == 0 || strcmp(value, "false") == 0) {
        return create_type(TYPE_BOOL);
    }
    
    return create_type(TYPE_UNKNOWN);
}

// Infer type from binary operation
static Type* infer_from_binary_op_by_kind(Type* left, Type* right, const char* operator);

static int ti_is_lane_kind(TypeKind k) {
    return k == TYPE_F32X4 || k == TYPE_F64X2 || k == TYPE_I32X4 || k == TYPE_I64X2 ||
           k == TYPE_I16X8 || k == TYPE_F32X8 || k == TYPE_I32X8 ||
           k == TYPE_F64X4 || k == TYPE_I64X4;
}

/* #480: the distinct-type rule typechecker.c's infer_binary_type applies (it
 * is the authority; this pass mirrors it so an inferred local gets the same
 * type): two different distinct types do not mix, the same distinct type on
 * both sides of an arithmetic or bitwise operator keeps it, and so does a
 * distinct lane type scaled by a scalar. */
Type* infer_from_binary_op(Type* left, Type* right, const char* operator) {
    if (!left || !right) return create_type(TYPE_UNKNOWN);
    int arith = strcmp(operator, "+") == 0 || strcmp(operator, "-") == 0 ||
                strcmp(operator, "*") == 0 || strcmp(operator, "/") == 0 ||
                strcmp(operator, "%") == 0 || strcmp(operator, "&") == 0 ||
                strcmp(operator, "|") == 0 || strcmp(operator, "^") == 0 ||
                strcmp(operator, "<<") == 0 || strcmp(operator, ">>") == 0;
    if (strcmp(operator, "=") != 0 && strcmp(operator, "in") != 0 &&
        left->distinct_name && right->distinct_name &&
        strcmp(left->distinct_name, right->distinct_name) != 0)
        return create_type(TYPE_UNKNOWN);
    Type* result = infer_from_binary_op_by_kind(left, right, operator);
    if (!arith || !result || result->kind == TYPE_UNKNOWN || result->distinct_name)
        return result;
    Type* dt = left->distinct_name ? left : right->distinct_name ? right : NULL;
    Type* other = dt == left ? right : left;
    if (dt && dt->kind == result->kind &&
        (other->distinct_name || (ti_is_lane_kind(dt->kind) && !ti_is_lane_kind(other->kind))))
        result->distinct_name = strdup(dt->distinct_name);
    return result;
}

/* #3045: an integer of any width, which moves a pointer by that much. */
static int is_offset_kind(TypeKind k) {
    return k == TYPE_INT || k == TYPE_INT64 || k == TYPE_UINT64 || k == TYPE_UINT32 ||
           k == TYPE_UINT16 || k == TYPE_UINT8 || k == TYPE_BYTE;
}

/* #3048: the pointer `p + n` is, element type and all; a distinct
 * pointer's is its base (typechecker.c's moved_pointer_type). */
static Type* moved_pointer_type(Type* p) {
    Type* t = clone_type(p);
    if (t && t->distinct_name) {
        free(t->distinct_name);
        t->distinct_name = NULL;
    }
    return t;
}

static Type* infer_from_binary_op_by_kind(Type* left, Type* right, const char* operator) {
    if (!left || !right) return create_type(TYPE_UNKNOWN);
    
    // Arithmetic operators: +, -, *, /, %
    if (strcmp(operator, "+") == 0 || strcmp(operator, "-") == 0 ||
        strcmp(operator, "*") == 0 || strcmp(operator, "/") == 0 ||
        strcmp(operator, "%") == 0) {
        if ((strcmp(operator, "+") == 0 || strcmp(operator, "-") == 0) &&
            left->kind == TYPE_DURATION && right->kind == TYPE_DURATION) {
            return create_type(TYPE_DURATION);
        }
        if ((strcmp(operator, "*") == 0 || strcmp(operator, "/") == 0) &&
            left->kind == TYPE_DURATION &&
            (right->kind == TYPE_INT || right->kind == TYPE_INT64 ||
             right->kind == TYPE_UINT64 || right->kind == TYPE_FLOAT)) {
            return create_type(TYPE_DURATION);
        }
        if (strcmp(operator, "*") == 0 &&
            right->kind == TYPE_DURATION &&
            (left->kind == TYPE_INT || left->kind == TYPE_INT64 ||
             left->kind == TYPE_UINT64 || left->kind == TYPE_FLOAT)) {
            return create_type(TYPE_DURATION);
        }
        if (strcmp(operator, "/") == 0 &&
            left->kind == TYPE_DURATION && right->kind == TYPE_DURATION) {
            return create_type(TYPE_FLOAT);
        }
        /* Floating wins over every integer kind, which is both what C's usual
         * arithmetic conversions say and what typechecker.c already did. This
         * pass had the int64 rule FIRST, so `long * 1.0` inferred int64 and
         * the float was discarded: the following division became integer
         * division and `(t * 1.0) / (n * 1.0)` printed 0 instead of 0.51,
         * with nothing warning. The same ordering also let int64 beat
         * longdouble. `int * 1.0` was unaffected and correct, so the two
         * spellings of the same arithmetic disagreed depending only on
         * whether the left operand came from a `long` (#1965). */
        /* #2146: lane-wise arithmetic — a lane with its own kind, or with a
         * scalar C splats across the lanes (typechecker.c is the authority;
         * this pass mirrors it so an inferred local gets the lane type). */
        if (left->kind == TYPE_F32X4 || right->kind == TYPE_F32X4 ||
            left->kind == TYPE_F64X2 || right->kind == TYPE_F64X2 ||
            left->kind == TYPE_I32X4 || right->kind == TYPE_I32X4 ||
            left->kind == TYPE_I64X2 || right->kind == TYPE_I64X2 ||
            left->kind == TYPE_I16X8 || right->kind == TYPE_I16X8 ||
            left->kind == TYPE_F32X8 || right->kind == TYPE_F32X8 ||
            left->kind == TYPE_I32X8 || right->kind == TYPE_I32X8 ||
            left->kind == TYPE_F64X4 || right->kind == TYPE_F64X4 ||
            left->kind == TYPE_I64X4 || right->kind == TYPE_I64X4) {
            TypeKind lane = ti_is_lane_kind(left->kind) ? left->kind : right->kind;
            return create_type(lane);
        }
        if (left->kind == TYPE_LONGDOUBLE || right->kind == TYPE_LONGDOUBLE) {
            return create_type(TYPE_LONGDOUBLE);
        }
        /* #2151: f32 arithmetic is f32 (see typechecker.c, which holds the
         * literal rule as well; this pass mirrors it at the call site). */
        if (left->kind == TYPE_FLOAT32 || right->kind == TYPE_FLOAT32) {
            Type* other = (left->kind == TYPE_FLOAT32) ? right : left;
            if (other->kind == TYPE_FLOAT32 || other->kind == TYPE_INT ||
                other->kind == TYPE_INT64 || other->kind == TYPE_UINT64 ||
                other->kind == TYPE_UINT32 || other->kind == TYPE_UINT16 ||
                other->kind == TYPE_UINT8 || other->kind == TYPE_BYTE) {
                return create_type(TYPE_FLOAT32);
            }
            return create_type(TYPE_FLOAT);
        }
        if (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT) {
            return create_type(TYPE_FLOAT);
        }
        /* #3045: a pointer moved by an integer of any width is a pointer:
         * `p + n` and `p - n`, `n + p`. Ahead of the long promotion below,
         * which made `p - n` with a `long` n a long, and then refused the
         * pointer the checker gives it (E0200). The pointer keeps its
         * element type: `nodes + 2` with `nodes: *Node` is a `*Node`, whose
         * fields read (#3048). */
        if ((strcmp(operator, "+") == 0 || strcmp(operator, "-") == 0) &&
            left->kind == TYPE_PTR && is_offset_kind(right->kind))
            return moved_pointer_type(left);
        if (strcmp(operator, "+") == 0 && is_offset_kind(left->kind) && right->kind == TYPE_PTR)
            return moved_pointer_type(right);
        /* If either is int64 (long), promote to int64. Not past an operand
         * this pass has no type for yet: `nodes + n`, with `nodes = base as
         * *Node` (a cast this pass leaves to the checker) and a long `n`,
         * was called a long, and the `*Node` the checker gives it did not
         * fit (E0200, #3048). The checker types such a value. */
        if ((left->kind == TYPE_INT64 || right->kind == TYPE_INT64) &&
            left->kind != TYPE_UNKNOWN && right->kind != TYPE_UNKNOWN) {
            return create_type(TYPE_INT64);
        }
        // ptr arithmetic for + and -: result is ptr (real pointer
        // offsetting). ptr - ptr would be ptrdiff_t, currently lowered
        // as int — leave as-is until a use case surfaces. The previous
        // version of this rule said `ptr +-*/ int → int` which silently
        // truncated 64-bit pointers when stored in an inferred-type
        // local variable; high-address heap allocations on Linux x86_64
        // (typically ~0x55_5555_5555_0000+) would get clobbered. Real
        // C ptr arithmetic — used by mquickjs port — needs ptr-result.
        /* (`p + n`, `p - n` and `n + p` are taken above, #3045.) */
        if (strcmp(operator, "+") == 0 || strcmp(operator, "-") == 0) {
            // ptr - ptr: caller doing pointer-difference arithmetic
            if (left->kind == TYPE_PTR && right->kind == TYPE_PTR &&
                strcmp(operator, "-") == 0) {
                return create_type(TYPE_INT64);
            }
        }
        // For *, /, % on ptr/int: keep the legacy "ptr-as-int" behavior
        // (some Aether code uses ptr to box int values; multiplying makes
        // no sense for real pointer arithmetic). Result is int.
        if ((left->kind == TYPE_PTR && right->kind == TYPE_INT) ||
            (left->kind == TYPE_INT && right->kind == TYPE_PTR)) {
            return create_type(TYPE_INT);
        }
        // If both are int, result is int
        if (left->kind == TYPE_INT && right->kind == TYPE_INT) {
            return create_type(TYPE_INT);
        }
        // String concatenation for +
        if (strcmp(operator, "+") == 0 && 
            (left->kind == TYPE_STRING || right->kind == TYPE_STRING)) {
            return create_type(TYPE_STRING);
        }
    }
    
    // Comparison operators: ==, !=, <, <=, >, >=
    if (strcmp(operator, "==") == 0 || strcmp(operator, "!=") == 0 ||
        strcmp(operator, "<") == 0 || strcmp(operator, "<=") == 0 ||
        strcmp(operator, ">") == 0 || strcmp(operator, ">=") == 0) {
        /* #2146: comparing lanes is lane-wise, so the result is the mask,
         * not a bool (typechecker.c holds the same rule). */
        if (left->kind == TYPE_F32X4 || right->kind == TYPE_F32X4 ||
            left->kind == TYPE_I32X4 || right->kind == TYPE_I32X4)
            return create_type(TYPE_I32X4);
        if (left->kind == TYPE_F64X2 || right->kind == TYPE_F64X2 ||
            left->kind == TYPE_I64X2 || right->kind == TYPE_I64X2)
            return create_type(TYPE_I64X2);   /* same width as its operands */
        if (left->kind == TYPE_I16X8 || right->kind == TYPE_I16X8)
            return create_type(TYPE_I16X8);   /* eight 16-bit mask lanes */
        if (left->kind == TYPE_F32X8 || right->kind == TYPE_F32X8 ||
            left->kind == TYPE_I32X8 || right->kind == TYPE_I32X8)
            return create_type(TYPE_I32X8);   /* eight 32-bit mask lanes */
        if (left->kind == TYPE_F64X4 || right->kind == TYPE_F64X4 ||
            left->kind == TYPE_I64X4 || right->kind == TYPE_I64X4)
            return create_type(TYPE_I64X4);   /* four 64-bit mask lanes */
        return create_type(TYPE_BOOL);
    }
    
    // Logical operators: &&, ||
    if (strcmp(operator, "&&") == 0 || strcmp(operator, "||") == 0) {
        return create_type(TYPE_BOOL);
    }
    
    return create_type(TYPE_UNKNOWN);
}

/* #2151: the numeric literal an operand IS — the node itself, or the
 * literal under a unary minus/plus (`v * -0.5` is as much a constant as
 * `v * 0.5`). NULL for anything else. */
static ASTNode* numeric_literal_operand(ASTNode* n) {
    if (!n) return NULL;
    if (n->type == AST_LITERAL) return n;
    if (n->type == AST_UNARY_EXPRESSION && n->child_count == 1 && n->value &&
        (strcmp(n->value, "-") == 0 || strcmp(n->value, "+") == 0) &&
        n->children[0] && n->children[0]->type == AST_LITERAL)
        return n->children[0];
    return NULL;
}

// Collect constraints from literals
void collect_literal_constraints(ASTNode* node, InferenceContext* ctx) {
    if (!node || node->type != AST_LITERAL) return;
    
    if (node->node_type && is_type_inferrable(node->node_type)) {
        Type* inferred = infer_from_literal(node->value);
        if (inferred->kind != TYPE_UNKNOWN) {
            add_constraint(ctx, node, inferred, "literal type inference");
            free_type(node->node_type);
            node->node_type = clone_type(inferred);
        }
        free_type(inferred);
    }
}

/* #2173: may a binding in the function being walked retype `existing`?
 *
 * The symbol table here is the program's own, flat: a function's locals are
 * pushed on top of it for the walk and popped at the end (see
 * collect_function_constraints). Popping removes what the walk ADDED; it
 * cannot restore what the walk OVERWROTE. So a local named like something
 * beneath the snapshot -- a function, an extern, a module's extern -- must
 * shadow it with a fresh entry, never retype it. `floor = loader.plane(...)`
 * in one test function had retyped the `extern floor(x: float) -> float` a
 * module declared, so the module's own `floor(x) as int` became a cast of a
 * pointer and failed to compile, in a file its author never touched. #1967
 * made parameters follow this rule; locals and destructure targets now do
 * too.
 *
 * Outside a function walk (a top-level binding) there is no walk id, and
 * the old behaviour stands. */
static int rebindable_symbol(InferenceContext* ctx, Symbol* existing) {
    if (!existing) return 0;
    if (ctx->walk_id == 0) return 1;
    return existing->walk_id == ctx->walk_id;
}

/* Is `node` a bare binding of the slice or optional `existing`, in the body
 * that declares it or one inside, with a value of another type it takes? */
static int keeps_slot_type(InferenceContext* ctx, const Symbol* existing, const ASTNode* node) {
    const Type* have = existing->type;
    if (ctx->walk_id == 0 || node->type != AST_VARIABLE_DECLARATION || !node->type_inferred ||
        !have || !(type_is_slice(have) || have->kind == TYPE_OPTIONAL))
        return 0;
    /* A parameter's entry names no owner; a local's body must be open. */
    if (existing->inferred_in && !existing->open_in) return 0;
    /* The value's own type: a named array's binding is typed `ptr` here. */
    Type* v = node->child_count > 0 && node->children[0] ? node->children[0]->node_type : NULL;
    return v && v->kind != TYPE_UNKNOWN && !types_equal(v, existing->type) &&
           is_assignable(v, existing->type);
}

/* Add a symbol for the walk in progress, stamped as the walk's own. */
static void add_walk_symbol(InferenceContext* ctx, const char* name, Type* type) {
    add_symbol(ctx->symbols, name, type, 0, 0, 0);
    /* add_symbol prepends: the new symbol is the list head. */
    if (ctx->symbols->symbols) ctx->symbols->symbols->walk_id = ctx->walk_id;
}

/* The value module_var_names stores for a `var` of the program's own, which
 * a module's code never reaches, and for a `var` of an imported module. */
#define PROGRAM_OWN_VAR ((void*)1)
#define MODULE_OWN_VAR  ((void*)2)

/* Is `name` a module-level `var` that a bare binding of the name writes, in
 * code merged from a module (`in_module`) or the program's own? A module's
 * code never reaches the program's own vars, as the checker's lookup and
 * codegen hide them from it (aether-ui
 * asks/aether-program-global-leaks-into-module-scope.md): there the binding
 * is the function's local. */
static int var_reached(const StrMap* vars, const char* name, int in_module) {
    if (!vars || !name || !strmap_has(vars, name)) return 0;
    return !(in_module && strmap_get(vars, name) == PROGRAM_OWN_VAR);
}

static int names_module_var(InferenceContext* ctx, const char* name) {
    return var_reached(ctx->module_vars, name, ctx->symbols && ctx->symbols->merged_from);
}

/* Is `node` a bare `name = value` that writes a module-level `var`: in a
 * walk that has no binding of the name, of a name the program has a `var`
 * of (the checker's rebound_global_var)? */
static int writes_module_var(InferenceContext* ctx, ASTNode* node) {
    if (!ctx->symbols || ctx->walk_id == 0 || node->type != AST_VARIABLE_DECLARATION ||
        !node->type_inferred || !names_module_var(ctx, node->value))
        return 0;
    Symbol* existing = lookup_symbol_local(ctx->symbols, node->value);
    return !(existing && rebindable_symbol(ctx, existing));
}

/* A binding in the walk whose value this pass cannot type yet (`f =
 * list.get(xs, 0)`, `f = ctx.h5` through a pointer, a call whose result is
 * inferred from its body) binds its name all the same, from here on, as the
 * checker's scope does. It used to bind nothing until it was typed, so a
 * read of the name fell through to whatever the program had of that name:
 * with `const f = "text"` above, `g = f` declared `g` a string, the next
 * pass could not retype `g`, and the checker refused `g = f` as a type
 * mismatch (a local of an actor's, a struct's or a message's name was
 * declared of that type the same way). The binding gets an entry of
 * unknown type, so the read stays untyped until the binding is typed.
 *
 * Which binding a name gets follows the language's rule (the checker's
 * rebound_global_var): a name the walk has bound already is that binding;
 * a bare `name = value` of a module-level `var` writes the global, so its
 * reads keep the global's entry; anything else is a new local of the walk,
 * shadowing a constant, a function, a type or an import of the name. */
static void bind_untyped_walk_local(InferenceContext* ctx, const char* name, int writes_module_var) {
    if (!ctx->symbols || ctx->walk_id == 0 || !name || strcmp(name, "_") == 0) return;
    Symbol* existing = lookup_symbol_local(ctx->symbols, name);
    if (existing && rebindable_symbol(ctx, existing)) return;
    if (writes_module_var && names_module_var(ctx, name)) return;
    add_walk_symbol(ctx, name, create_type(TYPE_UNKNOWN));
    ctx->symbols->symbols->inferred_in = ctx->scope_owner;
}

/* Walk ids are never reused, so a stamp left by an earlier pass over the
 * same function (whose symbols that pass's unwind removed anyway) can never
 * be mistaken for the current walk's. */
static unsigned g_next_walk_id = 0;
static unsigned new_walk_id(void) {
    if (++g_next_walk_id == 0) g_next_walk_id = 1;   /* 0 means "no walk" */
    return g_next_walk_id;
}

/* The first `return` with a value under `n`, not looking into nested
 * closures (a trailing block's returns are the closure's own, #2766); sets
 * *any_string when any such return is a string. */
static ASTNode* first_value_return(ASTNode* n, int* any_string) {
    if (!n || ast_is_own_function(n)) return NULL;
    if (n->type == AST_RETURN_STATEMENT && n->child_count > 0 && n->children[0] &&
        n->children[0]->type != AST_PRINT_STATEMENT) {
        Type* t = n->children[0]->node_type;
        if (t && t->kind == TYPE_STRING) *any_string = 1;
        return n;
    }
    ASTNode* first = NULL;
    for (int i = 0; i < n->child_count; i++) {
        ASTNode* r = first_value_return(n->children[i], any_string);
        if (r && !first) first = r;
    }
    return first;
}

/* #2745: what calling the closure literal `lit` yields, as far as this pass
 * can tell: the type of its first value `return`, or a string if any return
 * is one: the rule the checker's closure_literal_result_type and codegen's
 * C signature use. NULL when nothing is known yet (no value return, an
 * untyped one, or several values, which the checker types). */
static Type* closure_literal_result(ASTNode* lit) {
    if (!lit || lit->type != AST_CLOSURE) return NULL;
    ASTNode* body = NULL;
    for (int i = lit->child_count - 1; i >= 0; i--) {
        if (lit->children[i] && lit->children[i]->type == AST_BLOCK) {
            body = lit->children[i];
            break;
        }
    }
    int any_string = 0;
    ASTNode* ret = first_value_return(body, &any_string);
    if (!ret || ret->child_count != 1) return NULL;
    if (any_string) return create_type(TYPE_STRING);
    Type* t = ret->children[0]->node_type;
    if (!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_VOID) return NULL;
    return clone_type(t);
}

/* #2745: a local's inferred_closure once its bindings disagree: it stays
 * unknown for the rest of the walk. */
static ASTNode g_closure_disagrees;

/* #2745: the closure literal a call invokes, when this pass knows it: the
 * literal itself, or one a local is bound to (`k = |x| ...`, then `k(x)` or
 * `call(k, x)`). */
static ASTNode* called_closure_literal(ASTNode* call, InferenceContext* ctx) {
    if (!call || !call->value || !ctx->symbols) return NULL;
    ASTNode* callee = NULL;
    if (strcmp(call->value, "call") == 0 && call->child_count > 0) {
        callee = call->children[0];
        if (callee && callee->type == AST_CLOSURE) return callee;
        if (!callee || callee->type != AST_IDENTIFIER || !callee->value) return NULL;
    }
    const char* name = callee ? callee->value : call->value;
    Symbol* sym = lookup_symbol(ctx->symbols, name);
    if (!sym || sym->is_function || sym->inferred_closure == &g_closure_disagrees) return NULL;
    return sym->inferred_closure;
}

/* The function a bare call `name` in the DSL blocks being walked resolves
 * to through a block's receiver, or NULL for any other call, as
 * lookup_symbol resolves it in the checker's scopes: a name the program
 * binds itself keeps it (NULL): a name the block binds, the enclosing
 * function's locals and parameters, the program's own function of that
 * name. Otherwise, block by block from the innermost, a receiver that has
 * a `<receiver>_<name>` takes it. */
static Symbol* dsl_block_callee(InferenceContext* ctx, const char* name) {
    if (!ctx->symbols || ctx->dsl_depth == 0 || !name || strchr(name, '.')) return NULL;
    Symbol* from = ctx->symbols->symbols;
    for (int d = ctx->dsl_depth - 1; d >= 0; d--) {
        for (Symbol* s = from; s && s != ctx->dsl_heads[d]; s = s->next)
            if (s->name && strcmp(s->name, name) == 0) return NULL;
        from = ctx->dsl_heads[d];
    }
    if (dsl_name_is_programs(ctx->symbols, name)) return NULL;
    for (int d = ctx->dsl_depth - 1; d >= 0; d--) {
        /* As long as the two names are (#3569). */
        Symbol* f = lookup_symbol(ctx->symbols, aether_internf("%s_%s", ctx->dsl_receivers[d], name));
        if (f && f->is_function) return f;
    }
    return NULL;
}

/* #3064: the bindings of the body `owner` (a function, main or closure) as
 * this walk types them, gathered by one walk of the body the first time
 * one is typed (HoistJoins). */
static HoistJoins* body_joins(InferenceContext* ctx, ASTNode* owner) {
    if (!owner) return NULL;
    char key[32];
    snprintf(key, sizeof(key), "%p", (void*)owner);
    HoistJoins* j = (HoistJoins*)strmap_get(&ctx->hoist_joins, key);
    if (!j) {
        j = hoist_joins_new(owner);
        if (j) strmap_put(&ctx->hoist_joins, key, j);
    }
    return j;
}

/* #4252: a name bound first in one branch or loop body and again in another
 * is, inside each of them, what that body bound it to, as the checker's
 * scopes have it, and the join of its bindings only after them. This
 * table is flat, so a body's narrower type is put on the entry for as long
 * as the block runs. Left at the join there, `b = 7` in a body after one
 * that bound `b` to a float made `half = b / 2` a float, where the checker
 * and the same two bodies written the other way round have an int.
 *
 * Only an integer beside a join that is a float: between integers a wider
 * type holds the same value, and that is what it has always been. */
typedef struct BodyName {
    const char* name;
    unsigned body;
} BodyName;

static int is_integer_kind(TypeKind k) {
    return k == TYPE_INT || k == TYPE_INT64 || k == TYPE_UINT64 || k == TYPE_UINT32 ||
           k == TYPE_UINT16 || k == TYPE_UINT8 || k == TYPE_BYTE;
}

static int is_floating_kind(TypeKind k) {
    return k == TYPE_FLOAT || k == TYPE_FLOAT32 || k == TYPE_LONGDOUBLE;
}

/* `decl` binds the local `sym` in the block being walked; `joined` (taken)
 * is the join of the name's bindings where it was bound before, or NULL.
 * The type the entry has from here on, NULL for the declaration's own. */
static Type* bind_in_body(InferenceContext* ctx, Symbol* sym, const ASTNode* decl, Type* joined) {
    int narrows = joined && is_floating_kind(joined->kind) && is_integer_kind(decl->node_type->kind);
    if (sym->open_in) {
        /* Bound again in the body that bound it first, or in one inside
         * it: the local keeps its first type. */
        if (!narrows || !sym->type || !is_integer_kind(sym->type->kind)) return joined;
        sym->open_narrowed = 1;
        free_type(joined);
        return clone_type(sym->type);
    }
    if (ctx->body_id == 0) return joined;
    if (ctx->body_count == ctx->body_capacity) {
        ctx->body_capacity = ctx->body_capacity ? ctx->body_capacity * 2 : 32;
        ctx->body_names = (BodyName*)aether_xrealloc(
            ctx->body_names, (size_t)ctx->body_capacity * sizeof(BodyName));
    }
    BodyName* b = &ctx->body_names[ctx->body_count++];
    b->name = decl->value;
    b->body = sym->open_in = ctx->body_id;
    sym->open_narrowed = narrows;
    if (!narrows) return joined;
    free_type(joined);
    return clone_type(decl->node_type);
}

static void collect_block_constraints(ASTNode* block, InferenceContext* ctx) {
    unsigned outer = ctx->body_id;
    int mark = ctx->body_count;
    unsigned id = ctx->body_id = ++ctx->next_body_id;
    for (int i = 0; i < block->child_count; i++) collect_constraints(block->children[i], ctx);
    for (int i = mark; i < ctx->body_count; i++) {
        BodyName* b = &ctx->body_names[i];
        /* Gone already when the walk that added it has ended (a closure's,
         * a DSL block's local). */
        Symbol* sym = ctx->symbols ? lookup_symbol_local(ctx->symbols, b->name) : NULL;
        if (!sym || sym->open_in != id) continue;
        sym->open_in = 0;
        if (!sym->open_narrowed) continue;
        sym->open_narrowed = 0;
        Type* joined = hoist_joins_get(body_joins(ctx, ctx->scope_owner), b->name);
        if (!joined) continue;
        if (sym->type) free_type(sym->type);
        sym->type = joined;
    }
    ctx->body_count = mark;
    ctx->body_id = outer;
}

// Collect constraints from expressions
void collect_expression_constraints(ASTNode* node, InferenceContext* ctx) {
    if (!node) return;
    
    switch (node->type) {
        case AST_IF_EXPRESSION:
            /* #2745: an if-expression has the type of its branches, as the
             * checker gives it: two numeric branches' common type (#2854),
             * otherwise the then branch's, or the else branch's while the
             * then branch's is not known. Left untyped here, a local it binds
             * was untyped until the checker reached the binding, and the
             * hoists that declare a loop's or a branch's local ahead of its
             * block (hoist_decl_type) declared it so: a read of it before the
             * binding, the value the previous pass bound, was interpolated
             * as an int (#2741 for interpolations). */
            for (int i = 0; i < node->child_count; i++) {
                collect_constraints(node->children[i], ctx);
            }
            if (node->child_count >= 3 &&
                (!node->node_type || node->node_type->kind == TYPE_UNKNOWN)) {
                ASTNode* th = node->children[1];
                ASTNode* el = node->children[2];
                Type* t = branch_join_type(th ? th->node_type : NULL, th,
                                           el ? el->node_type : NULL, el);
                if (!t) {
                    Type* k = th ? th->node_type : NULL;
                    if (!k || k->kind == TYPE_UNKNOWN || k->kind == TYPE_VOID)
                        k = el ? el->node_type : NULL;
                    if (k && k->kind != TYPE_UNKNOWN && k->kind != TYPE_VOID) t = clone_type(k);
                }
                if (t) {
                    if (node->node_type) free_type(node->node_type);
                    node->node_type = t;
                }
            }
            break;

        case AST_BINARY_EXPRESSION:
            if (node->child_count >= 2) {
                collect_constraints(node->children[0], ctx);
                collect_constraints(node->children[1], ctx);
                
                Type* left_type = node->children[0]->node_type;
                Type* right_type = node->children[1]->node_type;

                /* #2151: a float literal beside an f32 operand counts as f32
                 * for the result. The literal's own node_type is left alone
                 * here: its "literal type inference" constraint holds the
                 * type read from its text, and a node that no longer matches
                 * its constraint never resolves. The typechecker, which runs
                 * after the constraints are solved, retypes the literal so
                 * codegen emits it with C's f suffix. */
                Type lit_l, lit_r;
                if (left_type && right_type && node->value &&
                    (strcmp(node->value, "+") == 0 || strcmp(node->value, "-") == 0 ||
                     strcmp(node->value, "*") == 0 || strcmp(node->value, "/") == 0 ||
                     strcmp(node->value, "%") == 0)) {
                    ASTNode* L = node->children[0];
                    ASTNode* R = node->children[1];
                    if (left_type->kind == TYPE_FLOAT32 && numeric_literal_operand(R) &&
                        right_type->kind == TYPE_FLOAT) {
                        lit_r = *right_type; lit_r.kind = TYPE_FLOAT32; right_type = &lit_r;
                    } else if (right_type->kind == TYPE_FLOAT32 && numeric_literal_operand(L) &&
                               left_type->kind == TYPE_FLOAT) {
                        lit_l = *left_type; lit_l.kind = TYPE_FLOAT32; left_type = &lit_l;
                    }
                }

                if (left_type && right_type && node->value) {
                    Type* result_type = infer_from_binary_op(left_type, right_type, node->value);
                    if (result_type->kind != TYPE_UNKNOWN) {
                        if (node->node_type) free_type(node->node_type);
                        node->node_type = result_type;
                    } else {
                        free_type(result_type);
                    }
                }
            }
            break;
            
        case AST_UNARY_EXPRESSION:
            /* The same rule as the typechecker's infer_unary_type: `-x` and
             * `~x` have x's type, `!x` is a bool. Without it a local bound
             * from a unary expression had no type in this pass, so
             * `n = -v` then `w = n * 2.0` on a lane `v` was a "type mismatch
             * in variable initialization". Address-of is left to the
             * typechecker. */
            if (node->child_count == 1 && node->value) {
                collect_constraints(node->children[0], ctx);
                Type* ot = node->children[0]->node_type;
                Type* rt = NULL;
                if (strcmp(node->value, "!") == 0)
                    rt = create_type(TYPE_BOOL);
                else if ((strcmp(node->value, "-") == 0 || strcmp(node->value, "~") == 0) &&
                         ot && ot->kind != TYPE_UNKNOWN)
                    rt = clone_type(ot);
                if (rt) {
                    if (node->node_type) free_type(node->node_type);
                    node->node_type = rt;
                }
            }
            break;

        case AST_STRING_INTERP:
            /* #2741: an interpolation is a string, whatever it holds. Left
             * untyped here, a local it binds was untyped until the checker
             * reached the binding, and the hoists that declare a loop's or a
             * branch's local ahead of its block (hoist_decl_type) declared
             * it so: a read of it before the binding, the value the previous
             * pass bound, was interpolated as an int. */
            for (int i = 0; i < node->child_count; i++) {
                collect_constraints(node->children[i], ctx);
            }
            if (!node->node_type || node->node_type->kind == TYPE_UNKNOWN) {
                if (node->node_type) free_type(node->node_type);
                node->node_type = create_type(TYPE_STRING);
            }
            break;

        case AST_COMPOUND_ASSIGNMENT:
            // children[0] = operator, children[1] = RHS expression
            if (node->child_count >= 2) {
                collect_constraints(node->children[1], ctx);
                // Infer type from existing variable
                if (node->value && ctx->symbols) {
                    Symbol* sym = lookup_symbol(ctx->symbols, node->value);
                    if (sym && sym->type && sym->type->kind != TYPE_UNKNOWN) {
                        if (!node->node_type || node->node_type->kind == TYPE_UNKNOWN) {
                            if (node->node_type) free_type(node->node_type);
                            node->node_type = clone_type(sym->type);
                        }
                    }
                }
            }
            break;

        case AST_VARIABLE_DECLARATION:
        case AST_STATE_DECLARATION:
            // Always process initializer if present (even with explicit types)
            if (node->child_count > 0) {
                collect_constraints(node->children[0], ctx);

                /* A bare `name = value` of a module-level `var`, in a walk
                 * that has no binding of the name, writes the global: it is
                 * no local, and it has the global's type, as a re-bind of a
                 * local has the local's. It used to be entered as a local of
                 * the value's type, so after `f = 2` on a `var f: float` the
                 * read `g = f` declared `g` an int, and the 2.0 the global
                 * held was cut to 2. A value the global's type does not take
                 * as it is (a string into a `ptr` var, which C converts) keeps
                 * the value's type and its local, as before, for the checker
                 * to judge as it always has. */
                if (writes_module_var(ctx, node) && is_type_inferrable(node->node_type)) {
                    Symbol* global = lookup_symbol_local(ctx->symbols, node->value);
                    Type* value = node->children[0]->node_type;
                    if (global && global->type && global->type->kind != TYPE_UNKNOWN &&
                        value && value->kind != TYPE_UNKNOWN && is_assignable(value, global->type)) {
                        free_type(node->node_type);
                        node->node_type = clone_type(global->type);
                    }
                }

                // If declaration type is unknown, infer it from initializer
                if (is_type_inferrable(node->node_type)) {
                    Type* init_type = node->children[0]->node_type;
                    if (init_type && init_type->kind != TYPE_UNKNOWN) {
                        /* #892: a NAMED array initializer decays to a pointer
                         * (C array-to-pointer decay), so `ids = static_ids`
                         * (static_ids: byte[N]) infers `ids` as a plain `ptr`
                         * and a later `ids = heap` stays legal. Mirror the
                         * decay in the typechecker (infer path) so codegen
                         * emits `void* ids`, not an array declarator. An array
                         * LITERAL is not an identifier, so it still binds an
                         * array. */
                        if (type_is_sized_array(init_type) &&
                            node->children[0]->type == AST_IDENTIFIER) {
                            free_type(node->node_type);
                            node->node_type = create_type(TYPE_PTR);
                        } else {
                            free_type(node->node_type);
                            node->node_type = clone_type(init_type);
                            add_constraint(ctx, node, init_type, "variable initialization");
                        }
                    }
                }
            }
            /* Typed as the global above (on this pass or an earlier one): no
             * local, so the reads that follow keep the global's entry. */
            if (writes_module_var(ctx, node)) {
                Symbol* global = lookup_symbol_local(ctx->symbols, node->value);
                if (global && global->type && node->node_type &&
                    types_equal(node->node_type, global->type))
                    break;
            }
            /* #3064: the body's join of this name (below) reads it typed. */
            if (node->type == AST_VARIABLE_DECLARATION && node->value && ctx->scope_owner)
                hoist_joins_typed(body_joins(ctx, ctx->scope_owner), node);

            // Add variable to symbol table for later lookups (member access, etc.)
            if (node->value && node->node_type && node->node_type->kind != TYPE_UNKNOWN && ctx->symbols) {
                Symbol* existing = lookup_symbol_local(ctx->symbols, node->value);
                if (existing && !rebindable_symbol(ctx, existing)) existing = NULL;
                /* A slice or an optional bound again with a value it takes (an
                 * array viewed, a bare value wrapped) is the slice or the
                 * optional still: with the value's type, `w = u` after
                 * `u = [2, 5]` on an `int[] u` read `u` as an array, which a
                 * name decays to a `ptr` (#4294). */
                if (existing && keeps_slot_type(ctx, existing, node)) break;
                if (existing) {
                    /* A name bound again. This table is flat: the entry is
                     * what a use AFTER sibling branches resolves to, and
                     * codegen hoists such a local with the join of its
                     * branch types, so a second binding in the SAME body
                     * widens the entry to match (`if a { f = 1.5 } else
                     * { f = 2 }` then `${f}` is a float, not the last
                     * branch's int printed through %d; #2124). A binding
                     * from another function replaces it, as it always did
                     * — `src` is an int in one function and a `ptr`
                     * parameter in the next, and the walk is sequential.
                     * #3064: numbers join as an if-expression's branches
                     * do, each binding's value the arm a literal is read
                     * from, as codegen's hoisted declaration does
                     * (hoist_numeric_join): `x = -1` beside `x = u` (a
                     * uint32) is a long, `x = 0` beside it a uint32. Kept
                     * as the walk types the bindings (body_joins), not by
                     * a walk of the body at every one. */
                    Type* joined = NULL;
                    if (existing->inferred_in == ctx->scope_owner) {
                        Type* num = numeric_join_type(existing->type, node->node_type);
                        if (num) {
                            free_type(num);
                            joined = hoist_joins_get(body_joins(ctx, ctx->scope_owner),
                                                     node->value);
                        }
                    }
                    joined = bind_in_body(ctx, existing, node, joined);
                    if (existing->type) free_type(existing->type);
                    existing->type = joined ? joined : clone_type(node->node_type);
                    existing->inferred_in = ctx->scope_owner;
                } else {
                    // Add new symbol
                    add_walk_symbol(ctx, node->value, clone_type(node->node_type));
                    Symbol* fresh = lookup_symbol_local(ctx->symbols, node->value);
                    if (fresh) {
                        fresh->inferred_in = ctx->scope_owner;
                        bind_in_body(ctx, fresh, node, NULL);
                    }
                }
                /* #2745: a local of a function, main or closure remembers
                 * the closure literal it is bound to, as the checker's does
                 * (#2460): a call through it yields what the literal
                 * returns. Every binding must be such a literal, agreeing
                 * on that result, or it is known no more. Not an actor's
                 * state or a module `var`, which handlers and functions
                 * bind in no order this walk can follow. On this pass's
                 * symbol only. */
                Symbol* bound = lookup_symbol_local(ctx->symbols, node->value);
                if (bound && !bound->is_function && node->type == AST_VARIABLE_DECLARATION &&
                    ctx->walk_id != 0 && bound->walk_id == ctx->walk_id &&
                    bound->inferred_closure != &g_closure_disagrees) {
                    ASTNode* init = node->child_count > 0 ? node->children[0] : NULL;
                    ASTNode* lit = (init && init->type == AST_CLOSURE) ? init : NULL;
                    ASTNode* had = bound->inferred_closure;
                    if (lit && had && had != lit) {
                        Type* a = closure_literal_result(had);
                        Type* b = closure_literal_result(lit);
                        if (!a || !b || !types_equal(a, b)) lit = NULL;
                        if (a) free_type(a);
                        if (b) free_type(b);
                    }
                    bound->inferred_closure = lit ? lit : &g_closure_disagrees;
                }
            } else if (node->value && node->type == AST_VARIABLE_DECLARATION) {
                bind_untyped_walk_local(ctx, node->value, node->type_inferred);
            }
            break;

        case AST_TUPLE_DESTRUCTURE: {
            // a, b, _ = func() — last child is the RHS expression; preceding
            // children are the destructure lvalues (AST_VARIABLE_DECLARATIONs).
            // Without this case, destructured locals aren't visible in the
            // current function's symbol table, so `return v` after
            // `v, _ = some_tuple_call()` falls back to default inference (int).
            if (node->child_count >= 2) {
                int var_count = node->child_count - 1;
                ASTNode* rhs = node->children[var_count];

                // Process RHS so its tuple type gets resolved
                collect_constraints(rhs, ctx);

                Type* rhs_type = rhs ? rhs->node_type : NULL;
                int typed_tuple = rhs_type && rhs_type->kind == TYPE_TUPLE &&
                                  rhs_type->tuple_count == var_count;
                /* A slot this pass cannot type yet still binds its name;
                 * a slot of a module `var` writes the global. */
                for (int j = 0; j < var_count; j++) {
                    ASTNode* var = node->children[j];
                    Type* slot = typed_tuple ? rhs_type->tuple_types[j] : NULL;
                    if (var && (!slot || slot->kind == TYPE_UNKNOWN))
                        bind_untyped_walk_local(ctx, var->value, 1);
                }
                if (typed_tuple) {
                    // Bind each lvalue's slot type onto the corresponding
                    // AST_VARIABLE_DECLARATION node and into the symbol table.
                    for (int j = 0; j < var_count; j++) {
                        ASTNode* var = node->children[j];
                        if (!var) continue;
                        Type* slot = rhs_type->tuple_types[j];
                        if (!slot || slot->kind == TYPE_UNKNOWN) continue;

                        if (var->node_type) free_type(var->node_type);
                        var->node_type = clone_type(slot);

                        if (var->value && strcmp(var->value, "_") != 0 && ctx->symbols) {
                            Symbol* existing = lookup_symbol_local(ctx->symbols, var->value);
                            if (existing && !rebindable_symbol(ctx, existing)) existing = NULL;
                            /* A slot of a module `var` writes the global. */
                            if (!existing && ctx->walk_id != 0 && names_module_var(ctx, var->value)) {
                                continue;
                            } else if (existing) {
                                if (existing->type) free_type(existing->type);
                                existing->type = clone_type(slot);
                            } else {
                                add_walk_symbol(ctx, var->value, clone_type(slot));
                            }
                        }
                    }
                }
            }
            break;
        }
            
        case AST_IDENTIFIER:
            // Look up in symbol table. A function's symbol type is what a
            // call to it yields; an identifier is not a call, so a function
            // named as a value is left for the checker to type (#2055).
            if (ctx->symbols) {
                Symbol* sym = lookup_symbol(ctx->symbols, node->value);
                if (sym && sym->type && sym->type->kind != TYPE_UNKNOWN && !sym->is_function) {
                    if (!node->node_type || is_type_inferrable(node->node_type)) {
                        if (node->node_type) free_type(node->node_type);
                        node->node_type = clone_type(sym->type);
                    }
                }
            }
            break;
            
        case AST_FUNCTION_CALL:
            // Process argument expressions
            for (int i = 0; i < node->child_count; i++) {
                ASTNode* arg = node->children[i];
                /* A trailing block of a member-access call resolves its bare
                 * calls through the receiver, as the checker's scope for it
                 * does (#333): typed by the program's function of the same
                 * name instead, a `return note(n)` there gave the function
                 * around it a result its checked returns do not have. */
                const char* r = (ast_is_trailing_block(arg) && ctx->symbols &&
                                 ctx->dsl_depth < INFER_MAX_DSL_BLOCKS)
                    ? dsl_receiver_of_call(node, ctx->symbols) : NULL;
                if (r) {
                    ctx->dsl_receivers[ctx->dsl_depth] = strdup(r);
                    ctx->dsl_heads[ctx->dsl_depth] = ctx->symbols->symbols;
                    ctx->dsl_depth++;
                }
                collect_constraints(arg, ctx);
                if (r) {
                    ctx->dsl_depth--;
                    free(ctx->dsl_receivers[ctx->dsl_depth]);
                }
            }

            // Look up function definition to get return type
            if (node->value) {
                Symbol* func_sym = dsl_block_callee(ctx, node->value);
                if (node->annotation && strcmp(node->annotation, "ufcs") == 0) {
                    /* `r!.box()`: whose `box` it is depends on what `r` holds. */
                    char* callee = ufcs_callee(node, ctx->symbols, NULL);
                    func_sym = callee ? lookup_qualified_symbol(ctx->symbols, callee) : NULL;
                    free(callee);
                } else if (!func_sym) {
                    func_sym = lookup_qualified_symbol(ctx->symbols, node->value);
                }
                if (func_sym && func_sym->type) {
                    if (!node->node_type || node->node_type->kind == TYPE_UNKNOWN) {
                        /* Calling an fn-typed local (is_fnptr=1): the
                         * call's result type is the function-type's
                         * return slot, NOT the full function type.
                         * Without this carve-out, `result = fp(...)`
                         * would stamp `result` as having type
                         * `fn(int, int) -> int` instead of `int`.
                         * A function's symbol type is its result, so a
                         * function returning a fn pointer (`mk() ->
                         * Getter`) is no such local: its call is the fn
                         * pointer, not what calling that would give
                         * (#2634). */
                        if (func_sym->type->kind == TYPE_FUNCTION &&
                            func_sym->type->is_fnptr && !func_sym->is_function &&
                            func_sym->type->return_type) {
                            free_type(node->node_type);
                            node->node_type = clone_type(func_sym->type->return_type);
                        } else if (func_sym->type->kind == TYPE_FUNCTION &&
                                   !func_sym->type->is_fnptr && !func_sym->is_function) {
                            /* #2460: `f(x)` through a closure-typed local
                             * yields its result, not the closure: the
                             * signature's return slot when it has one, else
                             * nothing yet. The checker types it as it types
                             * `call(f, x)`, from the closure literal the
                             * local holds; stamping the closure type here
                             * made `r = f(x)` bind `r` as a closure. */
                            if (func_sym->type->return_type) {
                                free_type(node->node_type);
                                node->node_type = clone_type(func_sym->type->return_type);
                            }
                        } else {
                            // Function call inherits the function's return type
                            free_type(node->node_type);
                            node->node_type = clone_type(func_sym->type);
                        }
                    }
                }
            }
            /* #2745: a call of a closure literal, directly (`call(|| -> 1)`)
             * or through a local bound to one (`k()`, `call(k)`), yields what
             * the literal returns. Left untyped, a local bound by such a call
             * in a loop was declared ahead of the loop without a type, and a
             * read of it before the binding was interpolated as an int. */
            if (!node->node_type || node->node_type->kind == TYPE_UNKNOWN) {
                Type* r = closure_literal_result(called_closure_literal(node, ctx));
                if (r) {
                    if (node->node_type) free_type(node->node_type);
                    node->node_type = r;
                }
            }
            break;
            
        case AST_RETURN_STATEMENT:
        case AST_RETURN_FROM:
            // Infer from the return expression -- from EVERY one. `return a, b`
            // carries one child per tuple slot, and only the first used to be
            // visited, so a slot after it stayed untyped unless it happened to
            // be a local whose declaration infer_return_type_impl can read
            // back. A parameter has no such declaration: `return lo, hi` typed
            // `lo` and left `hi` UNKNOWN, and codegen reported it as
            // "unresolved type, defaulting to int" at the function, its return
            // and every destructuring caller (16 of them per program importing
            // des3, since moved to aether-extra-cryptography).
            for (int i = 0; i < node->child_count; i++) {
                collect_constraints(node->children[i], ctx);
            }
            if (node->child_count == 1) {
                if (!node->node_type || is_type_inferrable(node->node_type)) {
                    Type* expr_type = node->children[0]->node_type;
                    if (expr_type && expr_type->kind != TYPE_UNKNOWN) {
                        free_type(node->node_type);
                        node->node_type = clone_type(expr_type);
                    }
                }
            }
            break;
            
        case AST_MEMBER_ACCESS:
            // Member access: expr.field
            // Infer type from the struct field or Message type
            if (node->child_count > 0 && node->value) {
                ASTNode* base_expr = node->children[0];
                collect_constraints(base_expr, ctx);
                
                // Get the base expression's type
                Type* base_type = base_expr->node_type;
                
                // #1286: `s.len` on a slice / array is an int.
                if (base_type && base_type->kind == TYPE_ARRAY &&
                    strcmp(node->value, "len") == 0) {
                    free_type(node->node_type);
                    node->node_type = create_type(TYPE_INT);
                }
                // Handle Message type member access
                else if (base_type && base_type->kind == TYPE_MESSAGE) {
                    // Message has fields: type (int), sender_id (int), payload_int (int), payload_ptr (void*)
                    if (strcmp(node->value, "type") == 0 || 
                        strcmp(node->value, "sender_id") == 0 || 
                        strcmp(node->value, "payload_int") == 0) {
                        free_type(node->node_type);
                        node->node_type = create_type(TYPE_INT);
                    } else if (strcmp(node->value, "payload_ptr") == 0) {
                        free_type(node->node_type);
                        node->node_type = create_type(TYPE_VOID); // void* represented as void
                    }
                }
                // #1132 bitstruct field access: the field's declared type comes
                // straight off its AST_BITSTRUCT_FIELD node. The definition is
                // stashed on the bitstruct's global symbol at registration.
                else if (base_type && base_type->kind == TYPE_BITSTRUCT && ctx->symbols) {
                    Symbol* bs = lookup_type_symbol(ctx->symbols, base_type->struct_name);
                    if (bs && bs->node) {
                        for (int i = 0; i < bs->node->child_count; i++) {
                            ASTNode* f = bs->node->children[i];
                            if (f && f->type == AST_BITSTRUCT_FIELD && f->value &&
                                strcmp(f->value, node->value) == 0) {
                                free_type(node->node_type);
                                node->node_type = clone_type(f->node_type);
                                break;
                            }
                        }
                    }
                }
                // Handle struct type member access
                else if (base_type && base_type->kind == TYPE_STRUCT && ctx->symbols) {
                    // Look up the struct definition
                    Symbol* struct_sym = lookup_type_symbol(ctx->symbols, base_type->struct_name);
                    
                    if (struct_sym && struct_sym->node) {
                        ASTNode* struct_def = struct_sym->node;
                        // Find the field in the struct definition
                        for (int i = 0; i < struct_def->child_count; i++) {
                            ASTNode* field = struct_def->children[i];
                            if (field && field->type == AST_STRUCT_FIELD && 
                                field->value && strcmp(field->value, node->value) == 0) {
                                // Found matching field - use its type
                                if (field->node_type) {
                                    free_type(node->node_type);
                                    node->node_type = clone_type(field->node_type);
                                }
                                break;
                            }
                        }
                    }
                }
            }
            break;
            
        case AST_SLICE_EXPR:
            /* #1286 `s[lo..hi]`: a `T[]` over the base's elements. */
            for (int i = 0; i < node->child_count; i++)
                collect_constraints(node->children[i], ctx);
            if (node->child_count >= 1 && node->children[0]) {
                Type* bt = node->children[0]->node_type;
                if (bt && bt->kind == TYPE_ARRAY && bt->element_type) {
                    free_type(node->node_type);
                    node->node_type = create_array_type(clone_type(bt->element_type), -1);
                }
            }
            break;

        case AST_ARRAY_ACCESS:
            // Array access: arr[index]
            // Infer element type from array type
            if (node->child_count >= 2) {
                ASTNode* array_expr = node->children[0];
                ASTNode* index_expr = node->children[1];
                
                collect_constraints(array_expr, ctx);
                collect_constraints(index_expr, ctx);
                
                // Get array type and extract element type
                Type* array_type = array_expr->node_type;
                if (array_type && array_type->kind == TYPE_ARRAY && array_type->element_type) {
                    free_type(node->node_type);
                    node->node_type = clone_type(array_type->element_type);
                } else if (array_type && array_type->kind == TYPE_STRING) {
                    /* #3479: `s[i]` reads one byte of the string, as an
                     * `int` from 0 to 255. */
                    free_type(node->node_type);
                    node->node_type = create_type(TYPE_INT);
                } else if (array_type && array_type->kind == TYPE_PTR && array_type->element_type &&
                           array_type->element_type->kind != TYPE_UNKNOWN) {
                    /* #3527: `p[i]` on a typed pointer `*T` is a `T`. */
                    free_type(node->node_type);
                    node->node_type = clone_type(array_type->element_type);
                }
            }
            break;
            
        case AST_STRUCT_LITERAL:
            // Struct literal: StructName{ field: value, ... }
            // Look up struct definition to propagate field types
            if (node->value && ctx->symbols) {
                /* The type the literal names, also beside a local named
                 * like it (`Other = n` before `o = Other { ... }`). */
                Symbol* struct_sym = lookup_type_symbol(ctx->symbols, node->value);
                
                if (struct_sym && struct_sym->type && struct_sym->type->kind == TYPE_STRUCT) {
                    // Set the struct literal's type to the struct type
                    free_type(node->node_type);
                    node->node_type = clone_type(struct_sym->type);
                } else if (struct_sym && struct_sym->type &&
                           struct_sym->type->kind == TYPE_MESSAGE) {
                    /* #4018: a message's literal kept as a value has the
                     * message's value type, the struct of its name that a
                     * parameter `m: Msg` is. */
                    free_type(node->node_type);
                    node->node_type = create_type(TYPE_STRUCT);
                    node->node_type->struct_name = strdup(node->value);
                }
                
                // Process each field initializer and propagate types to struct definition
                for (int i = 0; i < node->child_count; i++) {
                    ASTNode* field_init = node->children[i];
                    if (field_init && field_init->type == AST_ASSIGNMENT && field_init->child_count > 0) {
                        // Collect constraints from the value expression
                        collect_constraints(field_init->children[0], ctx);
                        
                        Type* val_type = field_init->children[0]->node_type;
                        
                        // Propagate field type back to struct definition
                        if (struct_sym && struct_sym->node && val_type && val_type->kind != TYPE_UNKNOWN) {
                            ASTNode* struct_def = struct_sym->node;
                            const char* field_name = field_init->value;
                            
                            // Find matching field in struct definition
                            for (int j = 0; j < struct_def->child_count; j++) {
                                ASTNode* field = struct_def->children[j];
                                if (field && field->type == AST_STRUCT_FIELD && 
                                    field->value && strcmp(field->value, field_name) == 0) {
                                    // Update field type if it's unknown
                                    if (!field->node_type || field->node_type->kind == TYPE_UNKNOWN) {
                                        if (field->node_type) free_type(field->node_type);
                                        field->node_type = clone_type(val_type);
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            break;
            
        default:
            // Recursively collect from children
            for (int i = 0; i < node->child_count; i++) {
                collect_constraints(node->children[i], ctx);
            }
            break;
    }
}

// Infer return type from return statements in function body.
// Called with is_top_level=true only from infer_function_return_types; the
// recursive descent into control-flow children uses is_top_level=false.
// Given an identifier name, scan preceding siblings in a block for the
// variable declaration of that name and return the type of its initializer.
static Type* resolve_local_var_type(const char* name, ASTNode* block, int before_index, SymbolTable* symbols) {
    if (!name || !block) return NULL;
    for (int i = before_index - 1; i >= 0; i--) {
        ASTNode* stmt = block->children[i];
        if (!stmt) continue;

        // Tuple destructure: `name, _ = some_call()` — the destructure
        // node holds AST_VARIABLE_DECLARATION children for each lvalue
        // and the RHS expression as the last child. If `name` matches
        // one of the lvalues, return the type of the corresponding
        // tuple slot from the RHS's resolved tuple type. Without this
        // branch, callers like `target = build._get(ctx, key)` whose
        // body is `v, _ = map.get(ctx, key); return v` can't resolve
        // `_get`'s return type, defaulting it to int and breaking
        // every caller.
        if (stmt->type == AST_TUPLE_DESTRUCTURE && stmt->child_count >= 2) {
            int var_count = stmt->child_count - 1;
            ASTNode* rhs = stmt->children[var_count];
            for (int j = 0; j < var_count; j++) {
                ASTNode* var = stmt->children[j];
                if (!var || !var->value) continue;
                if (strcmp(var->value, name) != 0) continue;
                if (var->node_type && var->node_type->kind != TYPE_UNKNOWN) {
                    return clone_type(var->node_type);
                }
                if (rhs && rhs->node_type && rhs->node_type->kind == TYPE_TUPLE &&
                    j < rhs->node_type->tuple_count) {
                    Type* slot = rhs->node_type->tuple_types[j];
                    if (slot && slot->kind != TYPE_UNKNOWN) {
                        return clone_type(slot);
                    }
                }
                // RHS is a function call whose return type might be a
                // tuple resolved later in the inference loop — look it up.
                if (rhs && rhs->type == AST_FUNCTION_CALL && rhs->value && symbols) {
                    Symbol* func_sym = lookup_symbol(symbols, rhs->value);
                    if (!func_sym && strchr(rhs->value, '.')) {
                        func_sym = lookup_symbol(symbols, infer_dotted_as_c_name(rhs->value));
                    }
                    if (func_sym && func_sym->type &&
                        func_sym->type->kind == TYPE_TUPLE &&
                        j < func_sym->type->tuple_count) {
                        Type* slot = func_sym->type->tuple_types[j];
                        if (slot && slot->kind != TYPE_UNKNOWN) {
                            return clone_type(slot);
                        }
                    }
                }
                break;
            }
        }

        if (stmt->type == AST_VARIABLE_DECLARATION && stmt->value &&
            strcmp(stmt->value, name) == 0 && stmt->child_count > 0) {
            ASTNode* init = stmt->children[0];
            // Use node_type if already set
            if (init->node_type && init->node_type->kind != TYPE_UNKNOWN) {
                return clone_type(init->node_type);
            }
            // Recognize common expression types directly
            if (init->type == AST_STRING_INTERP) return create_type(TYPE_STRING);
            if (init->type == AST_NULL_LITERAL) return create_type(TYPE_PTR);
            if (init->type == AST_LITERAL && init->node_type)
                return clone_type(init->node_type);
            if (init->type == AST_ARRAY_LITERAL)
                return init->node_type ? clone_type(init->node_type) : create_type(TYPE_ARRAY);
            if (init->type == AST_STRUCT_LITERAL && init->node_type)
                return clone_type(init->node_type);
            // Function call — look up function return type in symbol table
            if (init->type == AST_FUNCTION_CALL && init->value && symbols) {
                Symbol* func_sym = lookup_symbol(symbols, init->value);
                if (func_sym && func_sym->type && func_sym->type->kind != TYPE_UNKNOWN)
                    return clone_type(func_sym->type);
            }
            break;
        }
    }
    return NULL;
}

// Walk the subtree rooted at `node` looking for multi-value return
// statements. For each untyped AST_IDENTIFIER slot, resolve the
// type from `outer_block`'s preceding siblings (where any
// destructure that introduced the local lives) and stamp it onto
// the slot's node_type. After this pass, the recursive
// infer_return_type_impl below sees a fully-typed tuple instead of
// one with UNKNOWN slots. See Bug #4 in
// tests/integration/multi_return_destructure_chain/.
//
// Bounded recursion: only descends into block-shaped children
// (AST_BLOCK, AST_IF_STATEMENT, AST_FOR_LOOP, AST_WHILE_LOOP,
// AST_SWITCH_STATEMENT, AST_MATCH_STATEMENT, AST_MATCH_ARM,
// AST_DEFER_STATEMENT). Doesn't descend into nested function or
// closure definitions — they have their own scopes.
static void preresolve_return_idents_in(ASTNode* node, ASTNode* outer_block,
                                        int outer_index, SymbolTable* symbols) {
    if (!node) return;

    if (node->type == AST_RETURN_STATEMENT && node->child_count > 1) {
        for (int i = 0; i < node->child_count; i++) {
            ASTNode* slot = node->children[i];
            if (!slot) continue;
            if (slot->type == AST_EXPRESSION_STATEMENT && slot->child_count > 0)
                slot = slot->children[0];
            if (slot->type != AST_IDENTIFIER || !slot->value) continue;
            if (slot->node_type && slot->node_type->kind != TYPE_UNKNOWN) continue;
            Type* local_type = resolve_local_var_type(slot->value, outer_block, outer_index, symbols);
            if (local_type) {
                if (slot->node_type) free_type(slot->node_type);
                slot->node_type = local_type;
            }
        }
        // Don't descend further — return statements terminate.
        return;
    }

    // Recurse into block-shaped children only. Skip function /
    // closure boundaries — those open new scopes whose locals can't
    // be resolved from `outer_block`.
    if (node->type == AST_FUNCTION_DEFINITION ||
        node->type == AST_BUILDER_FUNCTION ||
        node->type == AST_CLOSURE || node->type == AST_QUOTE) {
        return;
    }

    int recurse =
        node->type == AST_BLOCK ||
        node->type == AST_IF_STATEMENT ||
        node->type == AST_FOR_LOOP ||
        node->type == AST_WHILE_LOOP ||
        node->type == AST_SWITCH_STATEMENT ||
        node->type == AST_MATCH_STATEMENT ||
        node->type == AST_MATCH_ARM ||
        node->type == AST_DEFER_STATEMENT;
    if (!recurse) return;

    for (int i = 0; i < node->child_count; i++) {
        preresolve_return_idents_in(node->children[i], outer_block, outer_index, symbols);
    }
}

static Type* infer_return_type_impl(ASTNode* body, SymbolTable* symbols, bool is_top_level);

/* #2766: the type a `return` in a trailing block of statement `n` gives,
 * `f(x) { return v }`: the block runs inline, so its returns are the
 * function's. A closure's returns are its own. NULL when none is typed. */
static Type* trailing_block_return_type(ASTNode* n, SymbolTable* symbols) {
    for (int i = 0; n && i < n->child_count; i++) {
        ASTNode* c = n->children[i];
        if (!c || ast_is_own_function(c)) continue;
        if (ast_is_trailing_block(c)) {
            for (int j = c->child_count - 1; j >= 0; j--) {
                if (c->children[j] && c->children[j]->type == AST_BLOCK) {
                    Type* rt = infer_return_type_impl(c->children[j], symbols, false);
                    if (rt) return rt;
                    break;
                }
            }
            continue;
        }
        Type* rt = trailing_block_return_type(c, symbols);
        if (rt) return rt;
    }
    return NULL;
}

static Type* infer_return_type_impl(ASTNode* body, SymbolTable* symbols, bool is_top_level) {
    if (!body) return NULL;

    if (body->type == AST_RETURN_STATEMENT && body->child_count > 0) {
        // Multi-value return: return a, b → TYPE_TUPLE
        if (body->child_count > 1) {
            Type* tuple = create_type(TYPE_TUPLE);
            tuple->tuple_count = body->child_count;
            tuple->tuple_types = malloc(body->child_count * sizeof(Type*));
            int has_unknown = 0;
            for (int i = 0; i < body->child_count; i++) {
                ASTNode* val = body->children[i];
                if (val->node_type && val->node_type->kind != TYPE_UNKNOWN) {
                    tuple->tuple_types[i] = clone_type(val->node_type);
                } else if (val->type == AST_IDENTIFIER && val->value && symbols) {
                    Symbol* sym = lookup_symbol(symbols, val->value);
                    if (sym && sym->type && sym->type->kind != TYPE_UNKNOWN) {
                        tuple->tuple_types[i] = clone_type(sym->type);
                    } else {
                        tuple->tuple_types[i] = create_type(TYPE_UNKNOWN);
                        has_unknown = 1;
                    }
                } else if (val->type == AST_LITERAL && val->value) {
                    // Infer literal type from value
                    if (strcmp(val->value, "true") == 0 || strcmp(val->value, "false") == 0) {
                        tuple->tuple_types[i] = create_type(TYPE_BOOL);
                    } else {
                        // Check if numeric. Start is_num = 0 and require at
                        // least one numeric character to flip it on; an
                        // empty buffer (the "" literal in tuple slots) must
                        // resolve as TYPE_STRING, not TYPE_INT. See bug #2
                        // in tests/integration/multi_return_destructure_chain/.
                        int is_num = 0;
                        for (const char* p = val->value; *p; p++) {
                            if (*p >= '0' && *p <= '9') { is_num = 1; }
                            else if (*p != '-' && *p != '.')      { is_num = 0; break; }
                        }
                        tuple->tuple_types[i] = create_type(is_num ? TYPE_INT : TYPE_STRING);
                    }
                } else {
                    tuple->tuple_types[i] = create_type(TYPE_UNKNOWN);
                    has_unknown = 1;
                }
            }
            // If all elements have UNKNOWN type, return NULL
            // If partially resolved, still return it — codegen will use function return type
            if (has_unknown) {
                int all_unknown = 1;
                for (int i2 = 0; i2 < tuple->tuple_count; i2++) {
                    if (tuple->tuple_types[i2]->kind != TYPE_UNKNOWN) { all_unknown = 0; break; }
                }
                if (all_unknown) {
                    free_type(tuple);
                    return NULL;
                }
            }
            return tuple;
        }

        ASTNode* return_expr = body->children[0];
        // Unwrap AST_EXPRESSION_STATEMENT (created by implicit return wrapping)
        if (return_expr->type == AST_EXPRESSION_STATEMENT && return_expr->child_count > 0) {
            return_expr = return_expr->children[0];
        }
        if (return_expr->node_type && return_expr->node_type->kind != TYPE_UNKNOWN) {
            return clone_type(return_expr->node_type);
        }
        // node_type may not be set on identifiers — resolve via symbol table
        if (return_expr->type == AST_IDENTIFIER && return_expr->value && symbols) {
            Symbol* sym = lookup_symbol(symbols, return_expr->value);
            if (sym && sym->type && sym->type->kind != TYPE_UNKNOWN) {
                return clone_type(sym->type);
            }
        }
        // String interpolation always returns a string (ptr)
        if (return_expr->type == AST_STRING_INTERP) {
            return create_type(TYPE_STRING);
        }
    }

    // Arrow function: the body IS the return expression (not a block).
    // Only applies at the top level (direct child of the function node).
    if (is_top_level &&
        body->type != AST_BLOCK && body->type != AST_RETURN_STATEMENT) {
        if (body->node_type && body->node_type->kind != TYPE_UNKNOWN &&
            body->node_type->kind != TYPE_VOID) {
            return clone_type(body->node_type);
        }
        // Resolve identifier types via symbol table
        if (body->type == AST_IDENTIFIER && body->value && symbols) {
            Symbol* sym = lookup_symbol(symbols, body->value);
            if (sym && sym->type && sym->type->kind != TYPE_UNKNOWN) {
                return clone_type(sym->type);
            }
        }
        if (body->type == AST_STRING_INTERP) {
            return create_type(TYPE_STRING);
        }
    }

    // Only descend into control-flow nodes that may contain return statements.
    // This avoids mistaking a string literal inside print() for a return type.
    switch (body->type) {
        case AST_BLOCK:
            // Pre-resolve nested multi-value returns. The existing
            // direct-child pre-resolve below handles single-value
            // returns at the block's top level only. A multi-value
            // return inside an if/while/for body sees AST_IDENTIFIER
            // slots whose types were never set (the surrounding
            // destructure that introduced the local lives in `body`,
            // not in the nested body that holds the return).
            // preresolve_return_idents_in walks the subtree from
            // here, finds every multi-value AST_RETURN_STATEMENT,
            // and stamps each untyped AST_IDENTIFIER slot from this
            // outer block's resolve_local_var_type. After this pass,
            // the recursive infer_return_type_impl below sees a
            // fully-typed tuple instead of one with UNKNOWN slots.
            // Bug #4 in tests/integration/multi_return_destructure_chain/.
            for (int i = 0; i < body->child_count; i++) {
                preresolve_return_idents_in(body->children[i], body, i, symbols);
            }
            for (int i = 0; i < body->child_count; i++) {
                ASTNode* child = body->children[i];
                if (!child) continue;
                // For return statements in a block, resolve local variable types
                // from preceding siblings before recursing.
                if (child->type == AST_RETURN_STATEMENT && child->child_count > 0) {
                    ASTNode* ret_expr = child->children[0];
                    // Unwrap AST_EXPRESSION_STATEMENT (from implicit return)
                    if (ret_expr->type == AST_EXPRESSION_STATEMENT && ret_expr->child_count > 0)
                        ret_expr = ret_expr->children[0];
                    if (ret_expr->type == AST_IDENTIFIER && ret_expr->value &&
                        (!ret_expr->node_type || ret_expr->node_type->kind == TYPE_UNKNOWN)) {
                        Type* local_type = resolve_local_var_type(ret_expr->value, body, i, symbols);
                        if (local_type) return local_type;
                    }
                }
                Type* rt = infer_return_type_impl(child, symbols, false);
                if (rt) return rt;
            }
            break;
        case AST_IF_STATEMENT:
        case AST_FOR_LOOP:
        case AST_WHILE_LOOP:
        case AST_SWITCH_STATEMENT:
        case AST_MATCH_STATEMENT:
        case AST_MATCH_ARM:
        case AST_DEFER_STATEMENT:
            for (int i = 0; i < body->child_count; i++) {
                if (!body->children[i]) continue;
                Type* rt = infer_return_type_impl(body->children[i], symbols, false);
                if (rt) return rt;
            }
            break;
        default:
            /* Any other statement returns only through a trailing block
             * in its expressions. */
            return trailing_block_return_type(body, symbols);
    }

    return NULL;
}

Type* infer_return_type_from_body(ASTNode* body, SymbolTable* symbols) {
    return infer_return_type_impl(body, symbols, true);
}

// Collect constraints from function.
//
// Local variables declared inside this function are added to the symbol
// table while the body is processed, then unwound at the end so they
// don't leak into sibling functions. Without the unwind, `z` defined as
// a string local in one function and `z` destructured as a ptr local in
// another collide at the global table level — `lookup_symbol` returns
// either type depending on traversal order, producing spurious E0200
// "Type mismatch in variable initialization" diagnostics on later
// `something = z` assignments inside the second function.
//
// We unwind by snapshotting the head of the symbol list before processing
// and trimming back to it after. Function-level symbols (function
// definitions, externs, imports) are added by other code paths before any
// function body is visited, so they sit beneath the snapshot and are
// unaffected.
void collect_function_constraints(ASTNode* node, InferenceContext* ctx) {
    if (!node || (node->type != AST_FUNCTION_DEFINITION && node->type != AST_BUILDER_FUNCTION)) return;

    Symbol* saved_head = ctx->symbols ? ctx->symbols->symbols : NULL;
    unsigned prev_walk_id = ctx->walk_id;
    ctx->walk_id = new_walk_id();

    /* Issue #243 sealed scopes, #2614: while walking the body of a
     * cloned merged-module function, qualified calls resolve against
     * the imports of the module it was written in (e.g. `json.parse`
     * inside a merged http.client function). Save/restore the
     * SymbolTable origin, the same channel the typechecker uses, just
     * transient over this walk. */
    const char* saved_merged_from = ctx->symbols ? ctx->symbols->merged_from : NULL;
    if (node->origin_module && ctx->symbols) {
        ctx->symbols->merged_from = node->origin_module;
    }

    // Add parameters to symbol table so identifiers in function body can look them up
    int body_index = node->child_count - 1;
    /* A default argument's literals are typed here, before the parameters are
     * in scope (it cannot read them), for every call it is copied into: left
     * untyped, `1.5 as *Q` passed the check of what `as *Q` takes. */
    for (int i = 0; i < body_index; i++) {
        ASTNode* p = node->children[i];
        if (p && p->child_count > 0 && annotation_has_marker(p->annotation, "has_default"))
            collect_constraints(p->children[0], ctx);
    }
    for (int i = 0; i < body_index; i++) {
        ASTNode* param = node->children[i];
        if (param && param->value && param->node_type &&
            (param->type == AST_VARIABLE_DECLARATION || param->type == AST_PATTERN_VARIABLE)) {
            /* #1967: refine only a symbol THIS walk added. The unwind below
             * removes symbols added since `saved_head`, which is what keeps a
             * local in one function from colliding with a local in the next.
             * It cannot undo a MUTATION, so overwriting a symbol that sits
             * beneath the snapshot edits something the unwind will not restore.
             *
             * A function's own name is such a symbol. A module with a parameter
             * called `channel` overwrote the importing program's `channel()`
             * with the parameter's type, so `r = channel(a, b)` was typed
             * `*AnimChannel` and codegen assigned an int to a pointer, with no
             * diagnostic from aetherc at all. The two files shared no
             * identifier deliberately, and the module was three imports away.
             *
             * A parameter that shadows an outer name gets a fresh entry
             * instead. add_symbol prepends, so it wins lookups inside the body,
             * and the unwind removes it on the way out, which is what shadowing
             * should do anyway. */
            Symbol* existing = lookup_symbol(ctx->symbols, param->value);
            if (existing && rebindable_symbol(ctx, existing)) {
                // Ours, from an earlier pass over this same function: refine it
                // when we now have a more specific type.
                if (param->node_type->kind != TYPE_UNKNOWN) {
                    if (existing->type) free_type(existing->type);
                    existing->type = clone_type(param->node_type);
                }
            } else {
                add_walk_symbol(ctx, param->value, clone_type(param->node_type));
            }
        }
    }

    /* #2218: a builder body sees the injected `_builder: ptr`, as the
     * typechecker declares it. Without it here, `return _builder` stayed
     * untyped and codegen could not tell it needed the pointer-to-int cast
     * in a builder declared `-> int`. Scoped to this walk like a parameter. */
    if (node->type == AST_BUILDER_FUNCTION) {
        Symbol* existing = lookup_symbol(ctx->symbols, "_builder");
        if (!(existing && rebindable_symbol(ctx, existing))) {
            add_walk_symbol(ctx, "_builder", create_type(TYPE_PTR));
        }
    }

    // Collect constraints from function body
    if (body_index >= 0 && body_index < node->child_count) {
        ASTNode* prev_owner = ctx->scope_owner;
        ctx->scope_owner = node;
        collect_constraints(node->children[body_index], ctx);
        ctx->scope_owner = prev_owner;
    }

    // Unwind any symbols this function added so they don't pollute sibling
    // functions' lookups. Through pop_symbol, so the scope's hash index
    // (#2007) is unlinked in step with the list.
    if (ctx->symbols) {
        while (ctx->symbols->symbols && ctx->symbols->symbols != saved_head) {
            pop_symbol(ctx->symbols);
        }
    }

    if (ctx->symbols) ctx->symbols->merged_from = saved_merged_from;
    ctx->walk_id = prev_walk_id;
}

/* Unwind the symbols added to the walk's table since `head`, through
 * pop_symbol so the scope's hash index (#2007) is unlinked in step. */
static void unwind_symbols_to(InferenceContext* ctx, Symbol* head) {
    if (!ctx->symbols) return;
    while (ctx->symbols->symbols && ctx->symbols->symbols != head) {
        pop_symbol(ctx->symbols);
    }
}

/* An actor is walked as a scope of its own, as a function is: its states
 * are names of the actor, and each receive arm is a handler whose locals
 * are its own. The actor fell through to the generic walk, which never
 * unwound, so a handler's `f = spawn(Fetcher())` stayed in the program's
 * table for every walk after it, of every function in every module. A
 * module function with its own `f`, bound from a value this pass could not
 * type yet (`f = ctx.h5` through a pointer), then read the handler's `f`
 * in `g = f`, and `g` was declared an actor of a type that module had never
 * heard of.
 *
 * The actor gets a walk id, so its states and its handlers' locals are
 * stamped as its own and only they are rebound by a later binding of the
 * name: a handler assigning a state refines the state, as before, and
 * nothing of the program's is retyped. Each arm is unwound when it ends,
 * and the whole actor when it ends. */
static void collect_actor_constraints(ASTNode* actor, InferenceContext* ctx) {
    Symbol* actor_head = ctx->symbols ? ctx->symbols->symbols : NULL;
    unsigned prev_walk_id = ctx->walk_id;
    ctx->walk_id = new_walk_id();
    for (int i = 0; i < actor->child_count; i++) {
        ASTNode* child = actor->children[i];
        if (!child) continue;
        if (child->type != AST_RECEIVE_STATEMENT) {
            collect_constraints(child, ctx);
            continue;
        }
        for (int j = 0; j < child->child_count; j++) {
            Symbol* arm_head = ctx->symbols ? ctx->symbols->symbols : NULL;
            collect_constraints(child->children[j], ctx);
            unwind_symbols_to(ctx, arm_head);
        }
    }
    unwind_symbols_to(ctx, actor_head);
    ctx->walk_id = prev_walk_id;
}

// Main constraint collection
void collect_constraints(ASTNode* node, InferenceContext* ctx) {
    if (!node) return;
    
    switch (node->type) {
        case AST_BLOCK:
            collect_block_constraints(node, ctx);
            break;

        case AST_LITERAL:
            collect_literal_constraints(node, ctx);
            break;

        case AST_NULL_LITERAL:
            if (!node->node_type) node->node_type = create_type(TYPE_PTR);
            break;

        case AST_ARRAY_LITERAL:
            /* Infer the array type from the first element. #3067: `null`
             * and `none` have no type of their own (each takes its slot's),
             * so the first element that is neither decides: `[null, f]` is
             * an array of f's type, not of pointers, and `[none, x]` of x's
             * optional. All `null` is an array of pointers, as before. */
            if (node->child_count > 0) {
                int lead = 0;
                while (lead + 1 < node->child_count &&
                       (node->children[lead]->type == AST_NULL_LITERAL ||
                        node->children[lead]->type == AST_NONE_LITERAL))
                    lead++;
                for (int i = 0; i <= lead; i++) collect_constraints(node->children[i], ctx);
                Type* elem_type = node->children[lead]->node_type;
                if (elem_type && elem_type->kind != TYPE_UNKNOWN) {
                    // Create array type with dynamic size (-1)
                    Type* array_type = create_array_type(clone_type(elem_type), node->child_count);
                    /* The parser (and an earlier pass) may have stamped the
                     * literal already; constraints clone, so replace it. */
                    if (node->node_type) free_type(node->node_type);
                    node->node_type = array_type;
                    add_constraint(ctx, node, array_type, "array literal type inference");
                }
                // Collect constraints for the other elements
                for (int i = lead + 1; i < node->child_count; i++) {
                    collect_constraints(node->children[i], ctx);
                }
            }
            break;
            
        case AST_BUILDER_FUNCTION:
        case AST_FUNCTION_DEFINITION:
            collect_function_constraints(node, ctx);
            break;

        case AST_MAIN_FUNCTION: {
            /* #2173 / #2186: main is walked like any function -- its
             * bindings refine only symbols it added, and its locals leave
             * the table when the walk ends. They used to stay, so for every
             * walk after main's a local of main shadowed (or, once retyped,
             * stood in for) any function, extern or local of the same name,
             * and the typechecker leaned on the leftovers to read a local
             * bound in an `if` arm or loop body after it. It binds those
             * itself now (bind_if_arm_locals / bind_loop_body_locals). */
            Symbol* saved_head = ctx->symbols ? ctx->symbols->symbols : NULL;
            unsigned prev_walk_id = ctx->walk_id;
            ctx->walk_id = new_walk_id();
            ASTNode* prev_owner = ctx->scope_owner;
            ctx->scope_owner = node;
            collect_expression_constraints(node, ctx);
            ctx->scope_owner = prev_owner;
            if (ctx->symbols) {
                while (ctx->symbols->symbols && ctx->symbols->symbols != saved_head) {
                    pop_symbol(ctx->symbols);
                }
            }
            ctx->walk_id = prev_walk_id;
            break;
        }

        case AST_ACTOR_DEFINITION:
            collect_actor_constraints(node, ctx);
            break;

        case AST_CLOSURE:
        case AST_QUOTE: {   /* a quote's body is checked as a closure's */
            // A closure's locals belong to the enclosing walk.
            ASTNode* prev_owner = ctx->scope_owner;
            ctx->scope_owner = node;
            /* #2453: the closure's parameters shadow the enclosing
             * function's names for the body, as they do in the type checker.
             * This pass keeps one flat table per function, so `|v: int|`
             * inside a function with an `f32x4 v` saw the outer `v`, and
             * `w = v * 2` bound `w` as a lane. Each parameter gets a fresh
             * entry (an untyped one still shadows, as unknown), and
             * everything the closure added is unwound after it: its
             * parameters and its own locals are not names of the enclosing
             * function. Writes to an outer variable still land, since that
             * symbol is below the snapshot and is updated in place. */
            Symbol* saved_head = ctx->symbols ? ctx->symbols->symbols : NULL;
            if (ctx->symbols) {
                for (int i = 0; i < node->child_count; i++) {
                    ASTNode* p = node->children[i];
                    if (p && p->type == AST_CLOSURE_PARAM && p->value) {
                        add_walk_symbol(ctx, p->value,
                                        p->node_type ? clone_type(p->node_type)
                                                     : create_type(TYPE_UNKNOWN));
                    }
                }
            }
            collect_expression_constraints(node, ctx);
            if (ctx->symbols) {
                while (ctx->symbols->symbols && ctx->symbols->symbols != saved_head) {
                    pop_symbol(ctx->symbols);
                }
            }
            ctx->scope_owner = prev_owner;
            break;
        }

        case AST_STRUCT_DEFINITION:
            // Struct fields with initializers
            for (int i = 0; i < node->child_count; i++) {
                collect_constraints(node->children[i], ctx);
            }
            break;
            
        default:
            collect_expression_constraints(node, ctx);
            break;
    }
}

// Check if there are unresolved types
int has_unresolved_types(InferenceContext* ctx) {
    if (!ctx || !ctx->constraints) return 0;
    for (int i = 0; i < ctx->constraint_count; i++) {
        if (!ctx->constraints[i].resolved) {
            return 1;
        }
    }
    return 0;
}

// Propagate known types through constraint graph
void propagate_known_types(InferenceContext* ctx) {
    // Track progress for iterative propagation
    int progress = 0;
    (void)progress;  // Reserved for future iterative algorithm
    
    for (int i = 0; i < ctx->constraint_count; i++) {
        TypeConstraint* constraint = &ctx->constraints[i];
        
        if (constraint->resolved) continue;
        
        ASTNode* node = constraint->node;
        Type* required_type = constraint->required_type;
        
        // If node doesn't have a type or has unknown type, apply constraint
        if (!node->node_type || is_type_inferrable(node->node_type)) {
            if (node->node_type) {
                free_type(node->node_type);
            }
            node->node_type = clone_type(required_type);
            constraint->resolved = 1;
            progress = 1;
        }
        // If types match, mark as resolved
        else if (types_equal(node->node_type, required_type)) {
            constraint->resolved = 1;
            progress = 1;
        }
    }
}

// Solve constraints iteratively
int solve_constraints(InferenceContext* ctx) {
    ctx->iteration_count = 0;
    
    while (has_unresolved_types(ctx) && ctx->iteration_count < MAX_INFERENCE_ITERATIONS) {
        propagate_known_types(ctx);
        ctx->iteration_count++;
    }
    
    if (ctx->iteration_count >= MAX_INFERENCE_ITERATIONS) {
        report_ambiguous_types(ctx);
        return 0;
    }
    
    return 1;
}

// Report ambiguous types
void report_ambiguous_types(InferenceContext* ctx) {
    for (int i = 0; i < ctx->constraint_count; i++) {
        if (!ctx->constraints[i].resolved) {
            TypeConstraint* c = &ctx->constraints[i];
            aether_error_with_suggestion(
                c->reason ? c->reason : "cannot infer type",
                c->line, c->column,
                "add an explicit type annotation, e.g. x: int = ...");
        }
    }
}

// Propagate types from function call sites to function definitions
int propagate_function_call_types(ASTNode* program, SymbolTable* table);

/* Widening rank for the call-site parameter unification below.
 *
 * A parameter whose type is inferred from call sites used to keep whatever
 * the FIRST call site said and ignore every later one, so `f(2)` followed by
 * `f(9000000000)` pinned the parameter to `int` and truncated the second
 * argument to 410065409 -- a wrong number, order-dependent, with `ae check`
 * reporting no errors (#1972). Ranking the numeric kinds lets a later, wider
 * call site win, which is the direction that cannot lose information.
 *
 * 0 means "not a numeric kind this may widen through": those are left to the
 * first-writer rule, so nothing silently reinterprets a pointer or a string.
 * Signed and unsigned 64-bit share a rank deliberately -- neither widens into
 * the other, because that swap changes what a value means rather than how
 * much of it fits. */
static int param_widening_rank(TypeKind k) {
    switch (k) {
        case TYPE_BYTE:       return 1;
        case TYPE_INT:        return 2;
        case TYPE_INT64:      return 3;
        case TYPE_UINT64:     return 3;
        case TYPE_FLOAT32:    return 4;
        case TYPE_FLOAT:      return 5;
        case TYPE_LONGDOUBLE: return 6;
        default:              return 0;
    }
}

/* Call-site index for the propagation pass below.
 *
 * CRITICAL: the traversal here must stay identical to the one the
 * unification loop expects. It skips a function definition's parameter
 * nodes and descends only into the body, and it records nodes in
 * pre-order within each top-level node, in ascending top-level order.
 * The first call site to supply a type wins (later ones may only widen),
 * so a different visit order silently changes which type a parameter
 * gets. */
typedef struct {
    ASTNode* call;
    const char* key;
    unsigned hash;
    int top_index;
    int next;
} CallRef;

typedef struct {
    CallRef* refs;
    int count;
    int capacity;
    int* buckets;
    int* tails;
    int bucket_count;
    char** owned;
    int owned_count;
    int owned_capacity;
} CallIndex;

static unsigned call_index_hash(const char* s) {
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static void call_index_free(CallIndex* ix) {
    if (!ix) return;
    for (int i = 0; i < ix->owned_count; i++) free(ix->owned[i]);
    free(ix->owned);
    free(ix->refs);
    free(ix->buckets);
    free(ix->tails);
}

static int call_index_add(CallIndex* ix, ASTNode* call, const char* key, int top_index) {
    if (ix->count == ix->capacity) {
        int cap = ix->capacity ? ix->capacity * 2 : 64;
        CallRef* grown = (CallRef*)realloc(ix->refs, (size_t)cap * sizeof(CallRef));
        if (!grown) return 0;
        ix->refs = grown;
        ix->capacity = cap;
    }
    CallRef* r = &ix->refs[ix->count];
    r->call = call;
    r->key = key;
    r->hash = call_index_hash(key);
    r->top_index = top_index;
    r->next = -1;
    ix->count++;
    return 1;
}

static int call_index_own(CallIndex* ix, char* s) {
    if (ix->owned_count == ix->owned_capacity) {
        int cap = ix->owned_capacity ? ix->owned_capacity * 2 : 16;
        char** grown = (char**)realloc(ix->owned, (size_t)cap * sizeof(char*));
        if (!grown) return 0;
        ix->owned = grown;
        ix->owned_capacity = cap;
    }
    ix->owned[ix->owned_count++] = s;
    return 1;
}

static int call_index_collect(CallIndex* ix, ASTNode* tree, int top_index) {
    if (!tree) return 1;

    if (tree->type == AST_FUNCTION_DEFINITION || tree->type == AST_BUILDER_FUNCTION) {
        int body_idx = tree->child_count - 1;
        if (body_idx >= 0 && tree->children[body_idx]) {
            return call_index_collect(ix, tree->children[body_idx], top_index);
        }
        return 1;
    }

    if (tree->type == AST_FUNCTION_CALL && tree->value) {
        if (!call_index_add(ix, tree, tree->value, top_index)) return 0;
        /* A qualified call `mymath.double_it` also matches the definition
         * `mymath_double_it`, so it is indexed under both spellings, the
         * second as long as the first: a 512-byte copy cut a longer one
         * (#3569). */
        if (strchr(tree->value, '.')) {
            char* copy = strdup(infer_dotted_as_c_name(tree->value));
            if (!copy) return 0;
            if (!call_index_own(ix, copy)) { free(copy); return 0; }
            if (!call_index_add(ix, tree, copy, top_index)) return 0;
        }
    }

    for (int i = 0; i < tree->child_count; i++) {
        if (!call_index_collect(ix, tree->children[i], top_index)) return 0;
    }
    return 1;
}

static int call_index_build(CallIndex* ix, ASTNode* program) {
    memset(ix, 0, sizeof(*ix));
    for (int j = 0; j < program->child_count; j++) {
        if (!call_index_collect(ix, program->children[j], j)) return 0;
    }

    int n = 64;
    while (n < ix->count) n <<= 1;
    ix->bucket_count = n;
    ix->buckets = (int*)malloc((size_t)n * sizeof(int));
    ix->tails = (int*)malloc((size_t)n * sizeof(int));
    if (!ix->buckets || !ix->tails) return 0;
    for (int i = 0; i < n; i++) { ix->buckets[i] = -1; ix->tails[i] = -1; }

    for (int i = 0; i < ix->count; i++) {
        unsigned b = ix->refs[i].hash & (unsigned)(n - 1);
        if (ix->tails[b] < 0) ix->buckets[b] = i;
        else ix->refs[ix->tails[b]].next = i;
        ix->tails[b] = i;
    }
    return 1;
}

/* Unify the type `at` of a value given to `param`, a parameter by name, into
 * the parameter's: 1 when that changed it. */
static int unify_param_type(ASTNode* param, Type* at) {
    if ((!param->node_type || param->node_type->kind == TYPE_UNKNOWN) &&
        at && at->kind != TYPE_UNKNOWN) {
        if (param->node_type) free_type(param->node_type);
        param->node_type = clone_type(at);
        /* Record that THIS pass supplied the type. Only a type we
         * inferred may be widened below; one the author wrote is
         * authoritative, and widening it would change documented
         * semantics: `expect(got: int, ...)` relies on `int` wrapping
         * at 32 bits, and promoting it to int64 stops the wrap the
         * test exists to check. */
        param->type_inferred = 1;
        return 1;
    } else if (param->type_inferred && param->node_type && at) {
        /* Already pinned by an earlier call site. Take the wider
         * numeric kind rather than keeping whichever was seen first:
         * the narrow one truncates this argument, and which call site
         * the compiler happens to reach first is not something the
         * author controls (#1972). Only widens, only among the ranked
         * numeric kinds, and only over a type this pass inferred, so
         * an annotated parameter and a genuinely incompatible pair are
         * both left alone. */
        int cur = param_widening_rank(param->node_type->kind);
        int inc = param_widening_rank(at->kind);
        if (cur > 0 && inc > cur) {
            free_type(param->node_type);
            param->node_type = clone_type(at);
            return 1;
        }
    }
    return 0;
}

/* Unify one call site's argument types into the definition's parameters. A
 * named argument goes to the parameter of its name, wherever it is written
 * (#2850); the checker puts it there later. A positional argument goes to
 * the parameter at its position: the child at its index was a `where`
 * contract after an earlier parameter, and a parameter after it took the
 * argument before its own. */
static int propagate_call_site(ASTNode* call, ASTNode* func_def, int param_count) {
    int changed = 0;
    int arg_count = call->child_count;
    for (int i = 0; i < arg_count; i++) {
        ASTNode* arg = call->children[i];
        ASTNode* param = ast_param_at(func_def, i);
        if (arg && arg->type == AST_NAMED_ARG) {
            param = NULL;
            for (int p = 0; arg->value && p < param_count; p++) {
                ASTNode* c = func_def->children[p];
                if (c && (c->type == AST_VARIABLE_DECLARATION || c->type == AST_PATTERN_VARIABLE) &&
                    c->value && strcmp(c->value, arg->value) == 0) {
                    param = c;
                    break;
                }
            }
            arg = arg->child_count > 0 ? arg->children[0] : NULL;
        }
        if (!arg || !param) continue;
        /* #2898: a list pattern takes a slice of the elements the array or
         * slice given to it holds. */
        if (param->type == AST_PATTERN_LIST || param->type == AST_PATTERN_CONS) {
            /* The parser types the pattern a slice of unknown elements. */
            Type* pt = param->node_type;
            int untyped = !pt || pt->kind != TYPE_ARRAY || !pt->element_type ||
                          pt->element_type->kind == TYPE_UNKNOWN;
            Type* at = arg->node_type;
            if (untyped && at && at->kind == TYPE_ARRAY && at->element_type &&
                at->element_type->kind != TYPE_UNKNOWN) {
                if (param->node_type) free_type(param->node_type);
                param->node_type = create_array_type(clone_type(at->element_type), -1);
                changed++;
            }
            continue;
        }
        if (param->type != AST_VARIABLE_DECLARATION && param->type != AST_PATTERN_VARIABLE) continue;

        changed += unify_param_type(param, arg->node_type);
    }
    return changed;
}

// Propagate types from function call sites to function definitions.
// Returns the number of type updates made (0 = stable, nothing changed).
int propagate_function_call_types(ASTNode* program, SymbolTable* table) {
    (void)table;  // Unused for now
    if (!program) return 0;

    /* CRITICAL: one walk builds the callee -> call-sites index, then each
     * definition resolves against its own bucket. The previous shape walked
     * every top-level node once per definition, which is quadratic in the
     * number of functions and was measurable well inside the token cap
     * (#1995). The index is rebuilt per pass because the fixpoint loop
     * calls this repeatedly; only node types change between passes, never
     * the shape of the tree, so the walk order stays the one described on
     * call_index_collect. */
    CallIndex ix;
    if (!call_index_build(&ix, program)) {
        call_index_free(&ix);
        fprintf(stderr, "aetherc: out of memory building the call-site index\n");
        exit(1);
    }

    int total_changed = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* node = program->children[i];
        if (!node) continue;
        if ((node->type != AST_FUNCTION_DEFINITION && node->type != AST_BUILDER_FUNCTION) || !node->value) continue;

        const char* func_name = node->value;
        int param_count = node->child_count - 1; // Last child is body

        unsigned h = call_index_hash(func_name);
        for (int r = ix.buckets[h & (unsigned)(ix.bucket_count - 1)]; r >= 0; r = ix.refs[r].next) {
            CallRef* ref = &ix.refs[r];
            if (ref->top_index == i) continue;  // a function's own body is not scanned for calls to itself
            if (ref->hash != h || strcmp(ref->key, func_name) != 0) continue;
            total_changed += propagate_call_site(ref->call, node, param_count);
        }
    }

    call_index_free(&ix);
    return total_changed;
}
// Infer return types for all functions
// Scan AST for multi-return statements and fill UNKNOWN tuple elements
static void merge_tuple_returns(ASTNode* node, Type* merged) {
    if (!node || !merged || merged->kind != TYPE_TUPLE) return;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 1 &&
        node->child_count == merged->tuple_count) {
        for (int i = 0; i < node->child_count; i++) {
            ASTNode* val = node->children[i];
            if (merged->tuple_types[i]->kind == TYPE_UNKNOWN) {
                if (val->node_type && val->node_type->kind != TYPE_UNKNOWN) {
                    free_type(merged->tuple_types[i]);
                    merged->tuple_types[i] = clone_type(val->node_type);
                } else if (val->type == AST_LITERAL && val->value) {
                    // Infer literal type. Same fix as the matching site
                    // in infer_return_type_impl: start is_num = 0 so the
                    // empty-string literal "" doesn't decay to TYPE_INT.
                    // See bug #2 in tests/integration/multi_return_destructure_chain/.
                    int is_num = 0;
                    for (const char* p = val->value; *p; p++) {
                        if (*p >= '0' && *p <= '9') { is_num = 1; }
                        else if (*p != '-' && *p != '.')      { is_num = 0; break; }
                    }
                    free_type(merged->tuple_types[i]);
                    merged->tuple_types[i] = create_type(is_num ? TYPE_INT : TYPE_STRING);
                }
            }
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        merge_tuple_returns(node->children[i], merged);
    }
}

/* Enter, in `scope`, every name a function binds itself under `n`: its
 * locals, destructured slots, loop and pattern variables, not a nested
 * closure's. A bare binding of a module `var` writes the global and binds
 * nothing (bind_untyped_walk_local's rule). */
static void add_own_bindings(ASTNode* n, SymbolTable* scope, const StrMap* module_vars,
                             int in_module) {
    if (!n || ast_is_own_function(n)) return;
    if ((n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE) &&
        n->value && strcmp(n->value, "_") != 0 && !lookup_symbol_local(scope, n->value)) {
        int writes_global = n->type == AST_VARIABLE_DECLARATION && n->type_inferred &&
                            var_reached(module_vars, n->value, in_module);
        if (!writes_global) add_symbol(scope, n->value, create_type(TYPE_UNKNOWN), 0, 0, 0);
    }
    for (int i = 0; i < n->child_count; i++)
        add_own_bindings(n->children[i], scope, module_vars, in_module);
}

/* The scope a function's returns are typed in after its walk: the
 * program's table beneath an entry of unknown type for each name the
 * function binds itself. The walk's own symbols are unwound by then, so a
 * `return f` the walk left untyped (`f` bound from a value it could not
 * type yet, or an untyped parameter) was looked up in the program's table
 * and took a constant's type, or anything else the program has of the
 * name: the function returned a string. A name of the function's own is
 * the function's, typed or not. */
static SymbolTable* own_bindings_scope(ASTNode* fn, SymbolTable* table, const StrMap* module_vars) {
    SymbolTable* scope = create_symbol_table(table);
    int body_index = fn->child_count - 1;
    for (int i = 0; i < body_index; i++) {
        ASTNode* p = fn->children[i];
        if (p && p->value && strcmp(p->value, "_") != 0 && !lookup_symbol_local(scope, p->value))
            add_symbol(scope, p->value, create_type(TYPE_UNKNOWN), 0, 0, 0);
    }
    if (body_index >= 0)
        add_own_bindings(fn->children[body_index], scope, module_vars, fn->origin_module != NULL);
    return scope;
}

void infer_function_return_types(ASTNode* program, SymbolTable* table, const StrMap* module_vars) {
    if (!program) return;

    for (int i = 0; i < program->child_count; i++) {
        ASTNode* node = program->children[i];
        if (!node || (node->type != AST_FUNCTION_DEFINITION && node->type != AST_BUILDER_FUNCTION)) continue;

        // Infer return type from return statements. Also re-infer when
        // node_type is VOID, because earlier iterations may have guessed
        // VOID for a function whose body's `return v` referenced a local
        // whose type wasn't yet resolvable (e.g. destructured from a
        // call to a function whose own return type was still UNKNOWN).
        // Same logic for partially-resolved tuples: a TUPLE(string, UNKNOWN)
        // typed in iteration N may be refinable in iteration N+1 once
        // more function signatures are known. Without firing on
        // partially-resolved tuples the early guess sticks and codegen
        // emits the UNKNOWN slot as int. Bug #3 in
        // tests/integration/multi_return_destructure_chain/.
        int body_index = node->child_count - 1;
        if (body_index >= 0 && body_index < node->child_count) {
            int has_unknown_tuple_slot = 0;
            if (node->node_type && node->node_type->kind == TYPE_TUPLE) {
                for (int s = 0; s < node->node_type->tuple_count; s++) {
                    Type* slot = node->node_type->tuple_types[s];
                    if (!slot || slot->kind == TYPE_UNKNOWN) {
                        has_unknown_tuple_slot = 1;
                        break;
                    }
                }
            }
            if (!node->node_type ||
                node->node_type->kind == TYPE_UNKNOWN ||
                node->node_type->kind == TYPE_VOID ||
                has_unknown_tuple_slot) {
                SymbolTable* own = own_bindings_scope(node, table, module_vars);
                Type* return_type = infer_return_type_from_body(node->children[body_index], own);
                free_symbol_table(own);
                /* #3068: a function that returns `none` on one path and a
                 * `T` on another returns `T?`, as a clause set with a
                 * `none` clause (#3063) and an if-expression with a `none`
                 * arm do. The `none` names no type, and the `T` alone made
                 * the result a `T` the `none` reached C as. */
                if (return_type && return_type->kind != TYPE_OPTIONAL &&
                    return_type->kind != TYPE_TUPLE && return_type->kind != TYPE_VOID &&
                    return_type->kind != TYPE_UNKNOWN &&
                    ast_returns_literal(node->children[body_index], AST_NONE_LITERAL))
                    return_type = create_optional_type(return_type);
                if (return_type) {
                    if (node->node_type) free_type(node->node_type);
                    node->node_type = return_type;
                } else if (!node->node_type) {
                    // No explicit return, assume void (only on first pass).
                    free_type(node->node_type);
                    node->node_type = create_type(TYPE_VOID);
                }
            }
            // If return type is a tuple with UNKNOWN elements, merge from all returns
            if (node->node_type && node->node_type->kind == TYPE_TUPLE) {
                merge_tuple_returns(node, node->node_type);
            }
        }
    }
}

// Classic truncation-on-assign: inside a function returning `ptr`, the
// pattern
//     out = 0          // inferred as int (0 is a valid int literal)
//     if cond { out = some_ptr_call() }
//     return out       // emitted as `return out;` where out is `int`
// generates `int out = 0;` in C. On 64-bit targets the later ptr-typed
// write truncates to 32 bits; the caller then dereferences a junk
// pointer. The language accepts `0` as either int or ptr, so the
// declaration's type should widen when a subsequent assignment gives
// it a ptr value. This pass walks each function body once, finds the
// offending pattern, and widens both the decl's node_type and the
// symbol-table entry so codegen emits `void* out = NULL;`.
//
// Conservative on purpose:
//   - only triggers when the declaration's initializer is the literal 0
//     (not any int expression) — widening arbitrary int locals to ptr
//     would hide real type mismatches.
//   - only looks at assignments in the same block (and its children);
//     a ptr write in a later branch still counts.
static int is_literal_zero(ASTNode* init) {
    if (!init || init->type != AST_LITERAL || !init->value) return 0;
    const char* p = init->value;
    if (*p == '+' || *p == '-') p++;
    if (*p == '\0') return 0;
    for (; *p; p++) if (*p != '0') return 0;
    return 1;
}

/* Is this RHS a GENUINE pointer source, as opposed to an expression that
 * merely carries a (possibly wrong) TYPE_PTR annotation?
 *
 * The widen pass below exists for the `out = 0 ... out = <heap>` idiom, so
 * it should only fire when a later write is unmistakably a pointer: `null`,
 * a call (which returns whatever its signature says), a cast, heap.new, or
 * a bare identifier / member bound elsewhere. It must NOT trust the
 * node_type of arithmetic on the very variable being examined.
 *
 * That last case is the #1855 miscompile. In tls13_cert's parse_ipv4,
 * `octet = octet * 10 + (ch - 48)` is a BINARY_EXPRESSION whose node_type
 * had become TYPE_PTR -- only because `octet` had leaked as a ptr from an
 * unrelated scope into the shared symbol table. Treating that as a "ptr
 * write" widened the `octet = 0` declaration to void*, gcc then rejected
 * `void* * int`, and the loop was self-reinforcing: the widening was its own
 * evidence. Arithmetic that READS the name can never prove the name is a
 * pointer, so a BINARY_EXPRESSION (and any other non-source shape) is
 * rejected outright rather than consulted. */
static int rhs_is_genuine_ptr_source(ASTNode* rhs) {
    if (!rhs) return 0;
    switch (rhs->type) {
        case AST_NULL_LITERAL:
        case AST_FUNCTION_CALL:
        case AST_HEAP_NEW:
        case AST_IDENTIFIER:
        case AST_MEMBER_ACCESS:
        case AST_PTR_AS_STRUCT_CAST:
        case AST_PTR_AS_ARRAY_CAST:
        case AST_PTR_AS_FN_CAST:
            return rhs->node_type && rhs->node_type->kind == TYPE_PTR;
        default:
            return 0;
    }
}

static int assignment_to_is_ptr(ASTNode* node, const char* name) {
    if (!node) return 0;
    if (node->type == AST_ASSIGNMENT && node->child_count >= 2) {
        ASTNode* lhs = node->children[0];
        ASTNode* rhs = node->children[1];
        if (lhs && lhs->value && strcmp(lhs->value, name) == 0 &&
            rhs_is_genuine_ptr_source(rhs)) {
            return 1;
        }
    }
    // Reassignment via AST_VARIABLE_DECLARATION with the same name is
    // how Python-style reassigns lower in practice; RHS is children[0].
    if (node->type == AST_VARIABLE_DECLARATION && node->value &&
        strcmp(node->value, name) == 0 && node->child_count > 0) {
        ASTNode* rhs = node->children[0];
        if (rhs_is_genuine_ptr_source(rhs)) {
            return 1;
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        if (assignment_to_is_ptr(node->children[i], name)) return 1;
    }
    return 0;
}

static void widen_ptr_assigned_locals_in_block(ASTNode* block, SymbolTable* symbols) {
    if (!block) return;
    if (block->type == AST_BLOCK) {
        for (int i = 0; i < block->child_count; i++) {
            ASTNode* stmt = block->children[i];
            if (!stmt) continue;
            if (stmt->type == AST_VARIABLE_DECLARATION &&
                stmt->value && stmt->child_count > 0 &&
                stmt->node_type && stmt->node_type->kind == TYPE_INT &&
                is_literal_zero(stmt->children[0])) {
                // Scan later siblings (including nested blocks) for a
                // ptr-typed write to this name.
                int widen = 0;
                for (int j = i + 1; j < block->child_count; j++) {
                    if (assignment_to_is_ptr(block->children[j], stmt->value)) {
                        widen = 1;
                        break;
                    }
                }
                if (widen) {
                    free_type(stmt->node_type);
                    stmt->node_type = create_type(TYPE_PTR);
                    // Also tag the initializer so later code treats the
                    // literal 0 as a ptr-slot null (codegen reads this
                    // when emitting the `= ...` for the declaration).
                    free_type(stmt->children[0]->node_type);
                    stmt->children[0]->node_type = create_type(TYPE_PTR);
                    if (symbols) {
                        Symbol* sym = lookup_symbol(symbols, stmt->value);
                        if (sym) {
                            if (sym->type) free_type(sym->type);
                            sym->type = create_type(TYPE_PTR);
                        }
                    }
                }
            }
        }
    }
    // Recurse into children so nested blocks (if/while/for bodies) get
    // the same treatment for their own locals.
    for (int i = 0; i < block->child_count; i++) {
        widen_ptr_assigned_locals_in_block(block->children[i], symbols);
    }
}

static void widen_ptr_assigned_locals(ASTNode* program, SymbolTable* symbols) {
    if (!program) return;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* node = program->children[i];
        if (!node) continue;
        if (node->type != AST_FUNCTION_DEFINITION &&
            node->type != AST_BUILDER_FUNCTION) continue;
        // Only widen inside ptr-returning functions — widening in an
        // int-returning function would change the return type and
        // break code that genuinely wanted an int accumulator.
        if (!node->node_type || node->node_type->kind != TYPE_PTR) continue;
        for (int c = 0; c < node->child_count; c++) {
            ASTNode* child = node->children[c];
            if (child && child->type == AST_BLOCK) {
                widen_ptr_assigned_locals_in_block(child, symbols);
            }
        }
    }
}

/* #3061 review: the program's clause sets, as top-level function names
 * defined more than once, each with its count of clauses. */
static void clause_set_names(ASTNode* program, StrMap* counts) {
    strmap_init(counts);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c || !c->value ||
            (c->type != AST_FUNCTION_DEFINITION && c->type != AST_BUILDER_FUNCTION))
            continue;
        intptr_t k = (intptr_t)strmap_get(counts, c->value);
        strmap_put(counts, c->value, (void*)(k + 1));
    }
}

static int is_clause_set_name(const StrMap* counts, const char* name) {
    return name && (intptr_t)strmap_get(counts, name) >= 2;
}

/* Does `n` call a clause set, its own or another (`is_even(n) ->
 * is_odd(n - 1)`)? */
static int calls_clause_set(const ASTNode* n, const StrMap* counts) {
    if (!n) return 0;
    if (n->type == AST_FUNCTION_CALL && is_clause_set_name(counts, n->value)) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (calls_clause_set(n->children[i], counts)) return 1;
    return 0;
}

/* Does every clause of a set whose result is still unknown (one that gives
 * a value, not only `none`) call a clause set, its own or one it recurses
 * through, so it waits on what the sets' symbols say? */
static int recursion_waits(ASTNode* const* nodes, int n, const StrMap* counts) {
    int waiting = 0;
    for (int c = 0; c < n; c++) {
        ASTNode* cl = nodes[c];
        if (cl->node_type && cl->node_type->kind != TYPE_UNKNOWN) continue;
        if (!ast_has_value_return(cl) || ast_returns_only_literal(cl, AST_NONE_LITERAL)) continue;
        if (!calls_clause_set(cl, counts)) return 0;
        waiting++;
    }
    return waiting > 0;
}

/* #3061 review: a function written as several clauses is one function with
 * one result, the join of its clauses' (clause_set_join, which the checker
 * settles a set by as well). Settled here, as soon as every clause's result
 * is known and before a call of the set is typed: the set's symbol took the
 * first clause's result, a call took that, and a local bound from the call
 * kept it, so `x = f32mix(1, 1.5)` was an int while the call gave an f32,
 * and `w = narrow(1, -1, u)` cut a uint32 to an int. A set still waiting
 * leaves its symbol unknown (the sync below does not give it one clause's
 * result), unless what it waits on is its own result, and one the join
 * refuses is left to the checker, which says why. */
static void settle_clause_sets(ASTNode* program, SymbolTable* table, const StrMap* counts) {
    ASTNode** nodes = NULL;
    int cap = 0;
    for (int m = 0; m < strmap_count(counts); m++) {
        int k = (int)(intptr_t)strmap_value_at(counts, m);
        if (k < 2) continue;
        const char* name = strmap_key_at(counts, m);
        if (k > cap) {
            cap = k;
            nodes = aether_xrealloc(nodes, (size_t)cap * sizeof(ASTNode*));
        }
        int n = 0;
        for (int i = 0; i < program->child_count && n < k; i++) {
            ASTNode* c = program->children[i];
            if (c && c->value && !strcmp(c->value, name) &&
                (c->type == AST_FUNCTION_DEFINITION || c->type == AST_BUILDER_FUNCTION))
                nodes[n++] = c;
        }
        ClauseJoin cj;
        clause_set_join(nodes, n, &cj);
        if (cj.status == CLAUSE_JOIN_WAIT && recursion_waits(nodes, n, counts)) {
            /* A clause that waits only on a call of a clause set, its own
             * (`big(n) -> big(n - 1)`) or another it recurses through
             * (`is_even` and `is_odd`), is typed through the sets' symbols:
             * give the symbol the join of the clauses known so far, as the
             * first clause's result once was, and the set is settled on a
             * later pass. A clause waiting on anything else leaves the
             * symbol unknown, so no call is typed by a narrower result. */
            ASTNode** known = aether_xrealloc(NULL, (size_t)n * sizeof(ASTNode*));
            int nk = 0;
            for (int c = 0; c < n; c++)
                if (nodes[c]->node_type && nodes[c]->node_type->kind != TYPE_UNKNOWN)
                    known[nk++] = nodes[c];
            ClauseJoin pj;
            clause_set_join(known, nk, &pj);
            free(known);
            Symbol* fs = lookup_symbol(table, name);
            if (pj.status == CLAUSE_JOIN_OK && fs && fs->is_function &&
                (!fs->type || fs->type->kind == TYPE_UNKNOWN)) {
                if (fs->type) free_type(fs->type);
                fs->type = clone_type(pj.join);
            }
            if (pj.join) free_type(pj.join);
            continue;
        }
        if (cj.status != CLAUSE_JOIN_OK) {
            if (cj.join) free_type(cj.join);
            continue;
        }
        for (int c = 0; c < n; c++) {
            if (!clause_takes_set_result(nodes[c]) ||
                (nodes[c]->node_type && types_equal(nodes[c]->node_type, cj.join)))
                continue;
            if (nodes[c]->node_type) free_type(nodes[c]->node_type);
            nodes[c]->node_type = clone_type(cj.join);
        }
        Symbol* fs = lookup_symbol(table, name);
        if (fs && fs->is_function && (!fs->type || !types_equal(fs->type, cj.join))) {
            if (fs->type) free_type(fs->type);
            fs->type = clone_type(cj.join);
        }
        free_type(cj.join);
    }
    free(nodes);
}

/* Does `t` say what a parameter given it holds: a known type, down to the
 * element of a slice or an optional (`[]` and `none` have none of their
 * own)? */
static int type_is_settled(const Type* t) {
    if (!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_WILDCARD || t->kind == TYPE_VOID) return 0;
    if (t->kind == TYPE_ARRAY || t->kind == TYPE_OPTIONAL) return type_is_settled(t->element_type);
    return 1;
}

/* A parameter with no written type is given its default by the calls that
 * leave it out, so the default is one more call's argument to it: with no
 * type it was an int, and `f(a, b = 2.5)` read 2 in `f(1)` and a string
 * default did not compile. A clause set's parameter takes the default a call
 * of the set does (#4262). With each pass over the calls it widens a type
 * they gave, before a result is inferred from it; it gives a type of its own
 * (`fill`) once they have settled what they give, so a call's comes first. */
static int propagate_default_types(ASTNode* program, const StrMap* counts, int fill) {
    int changed = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* fn = program->children[i];
        if (!fn || !fn->value ||
            (fn->type != AST_FUNCTION_DEFINITION && fn->type != AST_BUILDER_FUNCTION)) continue;
        int has = 0, n = fn->child_count - 1;
        for (int c = 0; c < n && !has; c++)
            has = clause_set_default_param(&fn, 1, c, NULL) != NULL;
        if (!has) continue;
        ASTNode** nodes = &fn;
        int count = 1;
        if (is_clause_set_name(counts, fn->value)) {
            nodes = aether_xrealloc(NULL, (size_t)(intptr_t)strmap_get(counts, fn->value) * sizeof(ASTNode*));
            count = 0;
            for (int k = 0; k < program->child_count; k++) {
                ASTNode* c = program->children[k];
                if (c && c->value && !strcmp(c->value, fn->value) &&
                    (c->type == AST_FUNCTION_DEFINITION || c->type == AST_BUILDER_FUNCTION))
                    nodes[count++] = c;
            }
        }
        for (int pos = 0; pos < n; pos++) {
            ASTNode* from = clause_set_default_param(nodes, count, pos, NULL);
            if (!from || !type_is_settled(from->children[0]->node_type)) continue;
            for (int c = 0; c < count; c++) {
                ASTNode* p = ast_param_at(nodes[c], pos);
                if (p && (p->type == AST_VARIABLE_DECLARATION || p->type == AST_PATTERN_VARIABLE) &&
                    (fill || (p->node_type && p->node_type->kind != TYPE_UNKNOWN)))
                    changed += unify_param_type(p, from->children[0]->node_type);
            }
        }
        if (nodes != &fn) free(nodes);
    }
    return changed;
}

/* The program's module-level `var`s (`var x = 0`, `export var x = 0`),
 * merged modules' included, as the checker's module_var_named finds them. */
static void module_var_names(ASTNode* program, StrMap* out) {
    strmap_init(out);
    for (int i = 0; program && i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (c && c->type == AST_EXPORT_STATEMENT && c->child_count > 0) c = c->children[0];
        if (c && c->type == AST_CONST_DECLARATION && c->value &&
            c->annotation && strcmp(c->annotation, "global_var") == 0)
            /* A module's var of the name, where the program has one too,
             * is the one a module's code reaches. */
            if (c->origin_module || !strmap_has(out, c->value))
                strmap_put(out, c->value, c->origin_module ? MODULE_OWN_VAR : PROGRAM_OWN_VAR);
    }
}

// Main inference function
int infer_all_types(ASTNode* program, SymbolTable* table) {
    if (!program) return 0;

    StrMap clause_sets;
    clause_set_names(program, &clause_sets);

    StrMap module_vars;
    module_var_names(program, &module_vars);

    InferenceContext* ctx = create_inference_context(table, &module_vars);
    
    // Phase 1: Collect constraints from the entire program
    collect_constraints(program, ctx);
    
    // Phase 2: Solve basic constraints
    int success = solve_constraints(ctx);
    
    // Phase 3-5: Interleaved propagation + constraint solving.
    // Each pass: propagate call-site types into parameter definitions,
    // re-infer function return types, sync those return types into the
    // global function-symbol table (so call sites in other functions
    // resolve correctly on the next pass), then re-collect and re-solve.
    // This handles deep call chains (a->b->c->d) where each level needs
    // one propagation pass followed by one constraint-solve pass.
    //
    // The return-type sync inside the loop (rather than only after) is
    // load-bearing for tuple-destructured callers: `target = some_call()`
    // where some_call() returns `(ptr, string)`. Without per-iteration
    // sync, `some_call()`'s call-site node_type stays UNKNOWN until phase
    // 6, after which no further constraint pass runs to set `target`'s
    // type from the resolved tuple slot.
    for (int pass = 0; pass < MAX_INFERENCE_ITERATIONS; pass++) {
        int changed = propagate_function_call_types(program, table);
        changed += propagate_default_types(program, &clause_sets, 0);

        // Refresh function return types. Crucially, on iteration N this
        // produces a return type that uses iteration N-1's func_sym info
        // for any cross-function inference (e.g. resolving a destructure
        // local from the called function's tuple return). To converge,
        // we re-publish those return types onto the function symbols and
        // require child->node_type to be a *more specific* type (i.e.
        // not VOID/UNKNOWN) before incrementing `changed` — otherwise a
        // function whose body genuinely returns void would loop forever
        // re-syncing the same VOID.
        infer_function_return_types(program, table, &module_vars);
        settle_clause_sets(program, table, &clause_sets);   /* #3061 review */
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* child = program->children[i];
            if (!child || !child->value || !child->node_type) continue;
            if (child->type != AST_FUNCTION_DEFINITION &&
                child->type != AST_BUILDER_FUNCTION) continue;
            if (is_clause_set_name(&clause_sets, child->value)) continue;   /* settled above */
            if (child->node_type->kind == TYPE_UNKNOWN ||
                child->node_type->kind == TYPE_VOID) continue;
            Symbol* func_sym = lookup_symbol(table, child->value);
            if (!func_sym) continue;
            int sync = 0;
            if (!func_sym->type ||
                func_sym->type->kind == TYPE_UNKNOWN ||
                func_sym->type->kind == TYPE_VOID) {
                sync = 1;
            } else if (func_sym->type->kind == TYPE_TUPLE &&
                       child->node_type->kind == TYPE_TUPLE &&
                       func_sym->type->tuple_count == child->node_type->tuple_count) {
                // Sync only when the child's tuple is *strictly* more
                // specific — fewer UNKNOWN slots. Without strictness,
                // syncing TUPLE(s, UNKNOWN) → TUPLE(s, UNKNOWN) loops
                // forever and exhausts MAX_INFERENCE_ITERATIONS.
                int sym_unknown = 0, child_unknown = 0;
                for (int s = 0; s < func_sym->type->tuple_count; s++) {
                    Type* a = func_sym->type->tuple_types[s];
                    Type* b = child->node_type->tuple_types[s];
                    if (!a || a->kind == TYPE_UNKNOWN) sym_unknown++;
                    if (!b || b->kind == TYPE_UNKNOWN) child_unknown++;
                }
                if (child_unknown < sym_unknown) sync = 1;
            }
            if (sync) {
                if (func_sym->type) free_type(func_sym->type);
                func_sym->type = clone_type(child->node_type);
                changed++;
            }
        }

        free_inference_context(ctx);
        ctx = create_inference_context(table, &module_vars);
        collect_constraints(program, ctx);
        success = solve_constraints(ctx);

        if (changed == 0 && propagate_default_types(program, &clause_sets, 1) == 0) break;
    }

    // Phase 6: Infer function return types (now that return expressions have types)
    infer_function_return_types(program, table, &module_vars);
    settle_clause_sets(program, table, &clause_sets);   /* #3061 review */

    // Phase 7: Widen `out = 0` locals to ptr when a later assignment in
    // the same ptr-returning function is ptr-typed. See
    // widen_ptr_assigned_locals above for the rationale — prevents
    // silent pointer truncation on 64-bit targets.
    widen_ptr_assigned_locals(program, table);

    free_inference_context(ctx);
    strmap_free(&clause_sets);
    strmap_free(&module_vars);

    return success;
}
