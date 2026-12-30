#include "optimizer.h"
#include "../aether_error.h"
#include "../analysis/hoist.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <errno.h>
#include <limits.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

OptimizationStats global_opt_stats = {0, 0, 0, 0, 0};

void reset_optimization_stats(void) {
    global_opt_stats.constants_folded = 0;
    global_opt_stats.dead_code_removed = 0;
    global_opt_stats.tail_calls_detected = 0;
    global_opt_stats.series_loops_collapsed = 0;
    global_opt_stats.linear_loops_collapsed = 0;
}

void print_optimization_stats(void) {
    printf("Optimization Statistics:\n");
    printf("  Constants folded: %d\n", global_opt_stats.constants_folded);
    printf("  Dead code removed: %d\n", global_opt_stats.dead_code_removed);
    printf("  Tail calls detected: %d (optimized by C backend at -O2)\n", global_opt_stats.tail_calls_detected);
    printf("  Series loops collapsed: %d\n", global_opt_stats.series_loops_collapsed);
    printf("  Linear loops collapsed: %d\n", global_opt_stats.linear_loops_collapsed);
}

// Helper: check if node is a numeric literal constant (not string/bool)
static int is_constant(ASTNode* node) {
    if (!node || node->type != AST_LITERAL || !node->value) return 0;
    // Exclude booleans and strings from numeric constant folding
    if (node->node_type) {
        if (node->node_type->kind == TYPE_STRING) return 0;
        if (node->node_type->kind == TYPE_BOOL) return 0;
    }
    // Also check by value for untyped literals
    if (strcmp(node->value, "true") == 0 || strcmp(node->value, "false") == 0) return 0;
    return 1;
}

// Helper: get numeric value from literal
static double get_constant_value(ASTNode* node) {
    if (!node || !node->value) return 0.0;
    // Handle boolean literals: "true" = 1.0, "false" = 0.0
    if (strcmp(node->value, "true") == 0) return 1.0;
    if (strcmp(node->value, "false") == 0) return 0.0;
    return atof(node->value);
}

// Helper: create a literal node with a float value
static ASTNode* create_float_literal(double value, int line, int column) {
    char buffer[64];
    /* A float result is spelled as a float: 17 significant digits round-
     * trip every double, and a whole-number value keeps a `.0` so the C
     * literal is a double. `%.10g` wrote `2.5 * 2` as `5`, an int in C,
     * which read as a double through printf's `%g` was garbage, and had
     * already lost digits on the way. */
    snprintf(buffer, sizeof(buffer), "%.17g", value);
    if (!strpbrk(buffer, ".eEnN")) {
        size_t n = strlen(buffer);
        if (n + 2 < sizeof(buffer)) { buffer[n] = '.'; buffer[n + 1] = '0'; buffer[n + 2] = '\0'; }
    }
    ASTNode* node = create_ast_node(AST_LITERAL, buffer, line, column);
    node->node_type = create_type(TYPE_FLOAT);
    return node;
}

/* The numeric kinds a literal operand can have. The fold computes in the
 * kind the generated C computes in — `int` wraps at 32 bits, `long` at
 * 64, `uint64` is unsigned, and anything with a float is a double — so
 * a folded expression and the same expression over variables agree. */
typedef enum { LIT_OTHER, LIT_INT, LIT_INT64, LIT_UINT64, LIT_FLOAT } LiteralKind;

/* Parse an integer literal's spelling — decimal, 0x, 0o or 0b, with an
 * optional sign — into its magnitude. 0 when it is not one or does not
 * fit 64 bits. */
static int parse_integer_literal(const char* s, unsigned long long* magnitude, int* negative) {
    *negative = 0;
    if (*s == '-') { *negative = 1; s++; } else if (*s == '+') { s++; }
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) { base = 8; s += 2; }
    else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; s += 2; }
    if (!*s) return 0;
    errno = 0;
    char* end = NULL;
    *magnitude = strtoull(s, &end, base);
    return errno == 0 && end && *end == '\0';
}

/* The kind of a numeric literal: the type the checker stamped, or, for a
 * literal it did not reach, the narrowest kind its spelling fits. */
static LiteralKind literal_kind(ASTNode* node) {
    if (!is_constant(node)) return LIT_OTHER;
    if (node->node_type) {
        switch (node->node_type->kind) {
            case TYPE_INT:    return LIT_INT;
            case TYPE_INT64:  return LIT_INT64;
            case TYPE_UINT64: return LIT_UINT64;
            case TYPE_FLOAT:  return LIT_FLOAT;
            default:          return LIT_OTHER;
        }
    }
    unsigned long long magnitude;
    int negative;
    if (parse_integer_literal(node->value, &magnitude, &negative)) {
        if (magnitude <= (unsigned long long)INT_MAX) return LIT_INT;
        if (magnitude <= (unsigned long long)LLONG_MAX || negative) return LIT_INT64;
        return LIT_UINT64;
    }
    char* end = NULL;
    strtod(node->value, &end);
    return (end && end != node->value && *end == '\0') ? LIT_FLOAT : LIT_OTHER;
}

/* The value of an integer literal as the 64-bit two's-complement pattern
 * the generated C holds, so signed and unsigned kinds share one fold. */
static unsigned long long integer_literal_bits(ASTNode* node) {
    unsigned long long magnitude = 0;
    int negative = 0;
    if (!parse_integer_literal(node->value, &magnitude, &negative)) return 0;
    return negative ? 0ULL - magnitude : magnitude;
}

static void report_const_overflow(ASTNode* node, const char* msg) {
    AetherError w = {NULL, NULL, node->line, node->column, msg,
                     NULL, NULL, AETHER_WARN_CONST_OVERFLOW};
    aether_warning_report(&w);
}

/* Fold `left op right` over two integer literals in the kind the runtime
 * would use: uint64 if either is, else long if either is, else int.
 * Returns NULL for a division by zero, which has no value: it is left to
 * the runtime, where it panics (#3524); in a constant's initializer the
 * checker refused it before this runs. */
static ASTNode* fold_integer_binary(ASTNode* node, ASTNode* left, ASTNode* right,
                                    LiteralKind lk, LiteralKind rk) {
    const char* op = node->value;
    unsigned long long a = integer_literal_bits(left);
    unsigned long long b = integer_literal_bits(right);
    LiteralKind kind = (lk == LIT_UINT64 || rk == LIT_UINT64) ? LIT_UINT64
                     : (lk == LIT_INT64 || rk == LIT_INT64)   ? LIT_INT64
                     : LIT_INT;
    int is_signed = kind != LIT_UINT64;
    unsigned long long bits;
    int overflow = 0;
    if (strcmp(op, "+") == 0) {
        bits = a + b;
        if (is_signed) { long long r; overflow = __builtin_add_overflow((long long)a, (long long)b, &r); }
    } else if (strcmp(op, "-") == 0) {
        bits = a - b;
        if (is_signed) { long long r; overflow = __builtin_sub_overflow((long long)a, (long long)b, &r); }
    } else if (strcmp(op, "*") == 0) {
        bits = a * b;
        if (is_signed) { long long r; overflow = __builtin_mul_overflow((long long)a, (long long)b, &r); }
    } else if (strcmp(op, "/") == 0 || strcmp(op, "%") == 0) {
        if (b == 0) return NULL;
        int quotient = op[0] == '/';
        if (!is_signed) {
            bits = quotient ? a / b : a % b;
        } else {
            long long sa = (long long)a, sb = (long long)b;
            if (sa == LLONG_MIN && sb == -1) {
                /* #3524: the quotient wraps to itself and the remainder
                 * is 0, as the runtime computes them. */
                bits = quotient ? a : 0;
                overflow = quotient;
            } else {
                bits = (unsigned long long)(quotient ? sa / sb : sa % sb);
            }
        }
    } else {
        return NULL;
    }

    char buffer[32];
    TypeKind type;
    if (kind == LIT_INT) {
        /* The generated C computes the expression in `int`, so the fold
         * must land on the value the runtime produces, or a literal form
         * looks right while the identical expression over variables
         * wraps: `(250000000 - 200000000) * 50 / 225000000` once folded
         * to 11 against a runtime -7, which hid a benchmark runner's
         * overflow. Wrap, and warn: an int expression whose true value
         * does not fit is a bug essentially every time, and here the
         * compiler can prove it. */
        long long exact = (long long)bits;
        int wrapped = (int)exact;
        if ((long long)wrapped != exact) {
            const char* msg = "";
            msg = aether_internf(
                     "int constant expression overflows 32 bits: the exact value is "
                     "%lld, which wraps to %d at runtime. Widen a term to `long` "
                     "(e.g. `long x = a` then `x * b`) to keep the full value.",
                     exact, wrapped);
            report_const_overflow(node, msg);
        }
        snprintf(buffer, sizeof(buffer), "%d", wrapped);
        type = TYPE_INT;
    } else if (kind == LIT_INT64) {
        if (overflow) {
            const char* msg = "";
            msg = aether_internf(
                     "long constant expression overflows 64 bits and wraps to %lld at runtime.",
                     (long long)bits);
            report_const_overflow(node, msg);
        }
        snprintf(buffer, sizeof(buffer), "%lld", (long long)bits);
        type = TYPE_INT64;
    } else {
        snprintf(buffer, sizeof(buffer), "%llu", bits);
        type = TYPE_UINT64;
    }
    ASTNode* folded = create_ast_node(AST_LITERAL, buffer, node->line, node->column);
    folded->node_type = create_type(type);
    return folded;
}

static double literal_as_double(ASTNode* node, LiteralKind kind) {
    if (kind == LIT_FLOAT) return atof(node->value);
    unsigned long long bits = integer_literal_bits(node);
    return kind == LIT_UINT64 ? (double)bits : (double)(long long)bits;
}

/* Fold `left op right` where at least one side is a float literal, in
 * double, the way the generated C computes it. NULL leaves it to the
 * runtime (division by zero). */
static ASTNode* fold_float_binary(ASTNode* node, ASTNode* left, ASTNode* right,
                                  LiteralKind lk, LiteralKind rk) {
    const char* op = node->value;
    double a = literal_as_double(left, lk);
    double b = literal_as_double(right, rk);
    double result;
    if (strcmp(op, "+") == 0)      result = a + b;
    else if (strcmp(op, "-") == 0) result = a - b;
    else if (strcmp(op, "*") == 0) result = a * b;
    else if (strcmp(op, "/") == 0) { if (b == 0.0) return NULL; result = a / b; }
    else if (strcmp(op, "%") == 0) { if (b == 0.0) return NULL; result = fmod(a, b); }
    else return NULL;
    /* An infinite or NaN result has no C literal: `%.17g` spells it `inf` /
     * `nan`, which the C compiler reads as an undeclared identifier
     * (`1.0e308 * 10.0` did exactly that). Leave it to the runtime, which
     * computes the same IEEE value. */
    if (!isfinite(result)) return NULL;
    return create_float_literal(result, node->line, node->column);
}

// Constant folding for binary expressions
static ASTNode* fold_binary_expression(ASTNode* node) {
    if (!node || node->type != AST_BINARY_EXPRESSION) return node;
    if (node->child_count < 2) return node;

    ASTNode* left = node->children[0];
    ASTNode* right = node->children[1];

    // Recursively fold children first
    left = optimize_constant_folding(left);
    right = optimize_constant_folding(right);
    node->children[0] = left;
    node->children[1] = right;

    /* Both operands numeric literals: fold in the kind the runtime uses.
     * A duration, string or bool operand is left alone — a duration's
     * spelling (`500ms`) is not a number, and folding it as one gave
     * `1s + 500ms` the value 501. */
    LiteralKind lk = literal_kind(left);
    LiteralKind rk = literal_kind(right);
    if (lk == LIT_OTHER || rk == LIT_OTHER) return node;

    ASTNode* folded = (lk == LIT_FLOAT || rk == LIT_FLOAT)
                    ? fold_float_binary(node, left, right, lk, rk)
                    : fold_integer_binary(node, left, right, lk, rk);
    if (!folded) return node;

    global_opt_stats.constants_folded++;
    /* The whole folded subtree goes, operands included: the hand-rolled
     * teardown here released the children ARRAY but never the child
     * nodes, so every folded expression leaked its operands (#1667). */
    free_ast_node(node);
    return folded;
}

/* ---------------------------------------------------------------------------
 * Compile-time constant evaluation, phase-1 (issue #482)
 *
 * A HARD-WHITELISTED folder — emphatically NOT a general interpreter. A
 * general compile-time evaluator could synthesize std.fs / std.net calls
 * that slip past the `--emit=lib` capability gate, so only the explicit
 * whitelist below is ever folded. Everything else is left untouched here
 * and rejected upstream by `is_const_expression` in the typechecker.
 *
 * The whitelist (mirrors the typechecker's `is_const_expr_call`):
 *   string.from_int(<int const>)    -> decimal literal string
 *   string.from_long(<int const>)   -> decimal literal string
 *   string.from_float(<num const>)  -> %g literal string
 *   string.concat(<str const>, <str const>) -> concatenated literal string
 *
 * Arithmetic (+ - * / %) on numeric literals is folded by
 * fold_binary_expression above and predates this phase.
 * ------------------------------------------------------------------------- */

/* True when `name` is the dotted source spelling OR the underscored
 * C-symbol spelling of one of the whitelisted pure conversions. The
 * parser stores dotted callees (`string.from_int`); imported/merged
 * callees can arrive underscored (`string_from_int`), so accept both. */
/* Program root, for the shadow check below. Set by optimize_ast. */
static ASTNode* g_opt_program;

/* #1366: folding is only valid for the standard library's own primitive. When
   the program defines a top-level function under the same name, that
   definition is what the call resolves to, and folding would silently
   substitute the standard library's semantics for the user's body. */
static int user_shadows_builtin(const char* name) {
    if (!name || !g_opt_program) return 0;
    for (int i = 0; i < g_opt_program->child_count; i++) {
        ASTNode* child = g_opt_program->children[i];
        if (!child || child->is_imported) continue;
        if ((child->type == AST_FUNCTION_DEFINITION ||
             child->type == AST_BUILDER_FUNCTION) &&
            child->value && strcmp(child->value, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* #2007: the shadow scan walks every top-level function, and it used to run
 * first -- for every call in the program, four times, whichever name the
 * call had. It is now the last test, reached only by a call that spells one
 * of the whitelisted conversions, and its answer is remembered per program:
 * whether the user shadows `string.from_int` does not change between two
 * call sites. */
static struct { const char* dotted; int shadowed; } g_shadow_memo[8];
static int g_shadow_memo_count;

static int builtin_is_shadowed(const char* dotted) {
    for (int i = 0; i < g_shadow_memo_count; i++) {
        if (strcmp(g_shadow_memo[i].dotted, dotted) == 0) return g_shadow_memo[i].shadowed;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "string.%s", dotted);
    int shadowed = user_shadows_builtin(buf);
    if (!shadowed) {
        snprintf(buf, sizeof(buf), "string_%s", dotted);
        shadowed = user_shadows_builtin(buf);
    }
    if (g_shadow_memo_count < (int)(sizeof(g_shadow_memo) / sizeof(g_shadow_memo[0]))) {
        g_shadow_memo[g_shadow_memo_count].dotted = dotted;
        g_shadow_memo[g_shadow_memo_count].shadowed = shadowed;
        g_shadow_memo_count++;
    }
    return shadowed;
}

static int is_whitelisted_string_call(const char* name, const char* dotted) {
    if (!name) return 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "string.%s", dotted);
    int spelled = strcmp(name, buf) == 0;
    if (!spelled) {
        snprintf(buf, sizeof(buf), "string_%s", dotted);
        spelled = strcmp(name, buf) == 0;
    }
    if (!spelled) return 0;
    return !builtin_is_shadowed(dotted);
}

// Helper: create a string literal node (value carries the raw bytes; the
// codegen adds the surrounding quotes + escapes on emit).
static ASTNode* create_string_literal(const char* value, int line, int column) {
    ASTNode* node = create_ast_node(AST_LITERAL, value, line, column);
    if (node) node->node_type = create_type(TYPE_STRING);
    return node;
}

// True when `node` is a string literal we can read the bytes of.
static int is_string_literal(ASTNode* node) {
    return node && node->type == AST_LITERAL && node->value &&
           node->node_type && node->node_type->kind == TYPE_STRING;
}

/* Fold a whitelisted pure-conversion call on constant arguments into a
 * string literal. Returns the folded literal (and frees `node`) on
 * success, or `node` unchanged when the call is not in the whitelist /
 * its arguments are not constants / the value would not be representable.
 *
 * Width discipline: from_int folds in 32-bit, from_long in 64-bit. An
 * out-of-range argument for the chosen width is NOT folded — it is left
 * as the runtime call so behaviour is unchanged (no silently-wrong
 * literal). */
static ASTNode* fold_const_string_call(ASTNode* node) {
    if (!node || node->type != AST_FUNCTION_CALL || !node->value) return node;

    // string.from_int / string.from_long — one numeric-literal argument.
    int is_from_int  = is_whitelisted_string_call(node->value, "from_int");
    int is_from_long = is_whitelisted_string_call(node->value, "from_long");
    int is_from_flt  = is_whitelisted_string_call(node->value, "from_float");

    if ((is_from_int || is_from_long || is_from_flt) && node->child_count == 1) {
        ASTNode* arg = node->children[0];
        if (!is_constant(arg) || !arg->value) return node;  // non-literal arg: leave runtime call
        char buf[64];
        if (is_from_flt) {
            double v = get_constant_value(arg);
            snprintf(buf, sizeof(buf), "%g", v);
        } else {
            /* Parse the integer literal text directly (not through the
             * lossy double in get_constant_value) so 64-bit values past
             * 2^53 fold exactly. strtoll handles decimal and 0x; 0b / 0o
             * are uncommon as conversion args, so a literal we cannot
             * parse exactly is left as the runtime call. */
            errno = 0;
            char* end = NULL;
            const char* s = arg->value;
            long long v;
            if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
                v = strtoll(s + 2, &end, 2);
            } else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) {
                v = strtoll(s + 2, &end, 8);
            } else {
                v = strtoll(s, &end, 0);  // decimal / 0x
            }
            if (errno != 0 || !end || *end != '\0') return node;  // unparseable / overflow
            if (is_from_int) {
                // 32-bit width: an out-of-range value would print a
                // different string than the runtime int truncation, so
                // leave it as the runtime call rather than fold wrongly.
                if (v < -2147483647LL - 1 || v > 2147483647LL) return node;
                snprintf(buf, sizeof(buf), "%d", (int)v);
            } else {
                snprintf(buf, sizeof(buf), "%lld", v);
            }
        }
        ASTNode* folded = create_string_literal(buf, node->line, node->column);
        if (!folded) return node;
        global_opt_stats.constants_folded++;
        free_ast_node(node);
        return folded;
    }

    // string.concat(a, b) — two string-literal arguments fold to one literal.
    if (is_whitelisted_string_call(node->value, "concat") && node->child_count == 2) {
        ASTNode* a = node->children[0];
        ASTNode* b = node->children[1];
        if (!is_string_literal(a) || !is_string_literal(b)) return node;
        /* By length: a literal may hold a NUL (#2520). */
        size_t la = (size_t)ast_literal_length(a), lb = (size_t)ast_literal_length(b);
        char* joined = (char*)malloc(la + lb + 1);
        if (!joined) return node;
        memcpy(joined, a->value, la);
        memcpy(joined + la, b->value, lb);
        joined[la + lb] = '\0';
        ASTNode* folded = create_string_literal(NULL, node->line, node->column);
        if (folded) ast_set_literal_bytes(folded, joined, (int)(la + lb));
        free(joined);
        if (!folded) return node;
        global_opt_stats.constants_folded++;
        free_ast_node(node);
        return folded;
    }

    return node;
}

// Constant folding main function
ASTNode* optimize_constant_folding(ASTNode* node) {
    if (!node) return NULL;

    // Handle binary expressions
    if (node->type == AST_BINARY_EXPRESSION) {
        return fold_binary_expression(node);
    }

    // Recursively optimize children FIRST so nested constants (and
    // string-literal arguments produced by an inner fold) are available
    // before we try to fold this node.
    for (int i = 0; i < node->child_count; i++) {
        node->children[i] = optimize_constant_folding(node->children[i]);
    }

    // Whitelisted pure-conversion calls fold to a string literal once
    // their arguments are themselves constants.
    if (node->type == AST_FUNCTION_CALL) {
        return fold_const_string_call(node);
    }

    /* A `const` whose RHS folded to a string literal must have its
     * declared type updated to `string`: the parser inferred the type
     * from the original conversion call (which returns `ptr`), but the
     * folded RHS is now a literal string. The `#define`/local emit keys
     * off this type for the heap-string vs. literal decision. */
    if (node->type == AST_CONST_DECLARATION && node->child_count > 0 &&
        is_string_literal(node->children[0])) {
        int is_array = node->annotation &&
                       strcmp(node->annotation, "array_const") == 0;
        /* #2800: a `string?` var initialised with a string stays a
         * `string?`; its value is wrapped where it is emitted. */
        int is_optional = node->node_type && node->node_type->kind == TYPE_OPTIONAL;
        if (!is_array && !is_optional &&
            (!node->node_type || node->node_type->kind != TYPE_STRING)) {
            if (node->node_type) free_type(node->node_type);
            node->node_type = create_type(TYPE_STRING);
        }
    }

    return node;
}

// Helper: check if condition is a compile-time known constant (numeric or boolean)
static int is_constant_condition(ASTNode* node, int* is_truthy) {
    if (!node || !node->value) return 0;
    if (node->type == AST_LITERAL) {
        // Boolean literals
        if (strcmp(node->value, "true") == 0) { *is_truthy = 1; return 1; }
        if (strcmp(node->value, "false") == 0) { *is_truthy = 0; return 1; }
        // Numeric literals (exclude strings)
        if (node->node_type && node->node_type->kind == TYPE_STRING) return 0;
        /* A platform's (`_AE_ON_WINDOWS`, #4314) is known to the C compiler. */
        if (node->value[0] == '_') return 0;
        double val = atof(node->value);
        *is_truthy = (val != 0.0);
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Compile-time `when` / static-if resolution (issue #483)
//
// A `when COND { ... } else { ... }` is evaluated entirely at compile time:
// only the selected arm survives into type-checking and codegen. The dead
// arm parses but is pruned here, BEFORE typecheck runs (called from aetherc.c
// between parse and typecheck), so a platform-specific extern in the dead arm
// is never resolved, type-checked, or emitted.
//
// `target.os` / `target.arch` are compiler-provided compile-time string
// constants for the build target. They are sourced from the SAME C
// preprocessor macros the runtime's os.platform() uses (std/os/aether_os.c
// os_platform_raw), so the canonical names match across the toolchain:
// os ∈ {"windows","darwin","linux","freebsd","openbsd","netbsd",
// "dragonfly","solaris","wasm","unknown"}; arch ∈ {"x86_64","aarch64",
// "x86","arm","riscv64","loongarch64","ppc64","wasm","unknown"}. The target is the host
// unless --target-os / --target-arch say otherwise: `ae build --target=<triple>`
// passes them (tools/ae_cross.c cross_target_os_arch), so a cross build picks
// the arm for the machine it is building for.
// ---------------------------------------------------------------------------

/* Set by when_set_target for a cross build; NULL means the host. */
static const char* g_when_target_os = NULL;
static const char* g_when_target_arch = NULL;
static const char* g_when_target_platform = NULL;

static int name_in(const char* s, const char* const* names) {
    for (int i = 0; names[i]; i++) {
        if (strcmp(s, names[i]) == 0) return 1;
    }
    return 0;
}

int when_set_target(const char* os, const char* arch) {
    static const char* const oses[] = { "windows", "darwin", "linux", "freebsd", "openbsd",
                                        "netbsd", "dragonfly", "solaris", "wasm", NULL };
    static const char* const arches[] = { "x86_64", "aarch64", "x86", "arm", "riscv64",
                                          "loongarch64", "ppc64", "wasm", NULL };
    if (os && !name_in(os, oses)) return 0;
    if (arch && !name_in(arch, arches)) return 0;
    if (os) g_when_target_os = os;
    if (arch) g_when_target_arch = arch;
    return 1;
}

static const char* target_os_string(void) {
    if (g_when_target_os) return g_when_target_os;
#if defined(_WIN32) || defined(_WIN64)
    return "windows";
#elif defined(__APPLE__)
    return "darwin";
#elif defined(__linux__)
    return "linux";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__OpenBSD__)
    return "openbsd";
#elif defined(__NetBSD__)
    return "netbsd";
#elif defined(__DragonFly__)
    return "dragonfly";
#elif defined(__sun) && (defined(__SVR4) || defined(__svr4__))
    return "solaris";
#elif defined(__EMSCRIPTEN__) || defined(__wasi__) || defined(__wasm__)
    return "wasm";
#else
    return "unknown";
#endif
}

/* `target.platform`: the OS a program is built for, with the two that share
 * another's kernel and C macros told apart: "ios" from "macos" (target.os is
 * "darwin" for both) and "android" from "linux". Every other platform is its
 * target.os name. A module whose C differs between them (UIKit and AppKit,
 * bionic and glibc) chooses its `@source` and `@link` by this. */
int when_set_target_platform(const char* platform) {
    static const char* const platforms[] = { "windows", "macos", "ios", "linux", "android",
                                             "freebsd", "openbsd", "netbsd", "dragonfly",
                                             "solaris", "wasm", NULL };
    if (!platform || !name_in(platform, platforms)) return 0;
    g_when_target_platform = platform;
    return 1;
}

static const char* target_platform_string(void) {
    if (g_when_target_platform) return g_when_target_platform;
    const char* os = target_os_string();
    /* A cross build that named only the OS (an older ae, or another driver):
     * darwin is macOS, and every other OS is its own platform. */
    if (g_when_target_os) return strcmp(os, "darwin") == 0 ? "macos" : os;
#if defined(__ANDROID__)
    return "android";
#elif defined(__APPLE__)
#  if TARGET_OS_IPHONE
    return "ios";
#  else
    return "macos";
#  endif
#else
    return os;
#endif
}

static const char* target_arch_string(void) {
    if (g_when_target_arch) return g_when_target_arch;
#if defined(__x86_64__) || defined(_M_X64) || defined(__amd64__)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64";
#elif defined(__loongarch64) || (defined(__loongarch__) && defined(__loongarch_lp64))
    return "loongarch64";
#elif defined(__powerpc64__) || defined(__ppc64__)
    return "ppc64";
#elif defined(__EMSCRIPTEN__) || defined(__wasi__) || defined(__wasm__)
    return "wasm";
#else
    return "unknown";
#endif
}

// If `node` is the compiler-provided `target.os` / `target.arch` / `target.platform` member
// access, return its compile-time string value; otherwise NULL.
static const char* when_target_field_value(ASTNode* node) {
    if (!node || node->type != AST_MEMBER_ACCESS || !node->value) return NULL;
    if (node->child_count < 1 || !node->children[0]) return NULL;
    ASTNode* base = node->children[0];
    if (base->type != AST_IDENTIFIER || !base->value) return NULL;
    if (strcmp(base->value, "target") != 0) return NULL;
    if (strcmp(node->value, "os") == 0)   return target_os_string();
    if (strcmp(node->value, "arch") == 0) return target_arch_string();
    if (strcmp(node->value, "platform") == 0) return target_platform_string();
    return NULL;
}

// Result of evaluating a `when` condition at compile time.
typedef enum {
    WHEN_EVAL_ERROR = 0,   // not a recognised compile-time constant
    WHEN_EVAL_FALSE,
    WHEN_EVAL_TRUE
} WhenEvalResult;

// Evaluate a `when` condition expression to a compile-time boolean.
// Supported forms (composed freely with `&&`, `||`, `!`, and parens):
//   - target.os == "<str>" / target.os != "<str>"
//   - target.arch == "<str>" / target.arch != "<str>"
//   - target.platform == "<str>" / target.platform != "<str>"
//   - "<str>" == "<str>" (and !=) between any two constant strings
//   - boolean literals `true` / `false`
//   - a numeric literal (nonzero is true) — lets `when 1 {}` work
// Returns WHEN_EVAL_ERROR for anything not reducible to a constant bool;
// the caller turns that into a clear compile error rather than guessing.
static WhenEvalResult when_eval_condition(ASTNode* cond) {
    if (!cond) return WHEN_EVAL_ERROR;

    // Parenthesised / passthrough wrappers: a unary `!` is the only
    // operator we special-case; otherwise fall through to literal/binary.
    if (cond->type == AST_UNARY_EXPRESSION && cond->value &&
        strcmp(cond->value, "!") == 0 && cond->child_count >= 1) {
        WhenEvalResult inner = when_eval_condition(cond->children[0]);
        if (inner == WHEN_EVAL_ERROR) return WHEN_EVAL_ERROR;
        return inner == WHEN_EVAL_TRUE ? WHEN_EVAL_FALSE : WHEN_EVAL_TRUE;
    }

    if (cond->type == AST_LITERAL && cond->value) {
        if (strcmp(cond->value, "true") == 0) return WHEN_EVAL_TRUE;
        if (strcmp(cond->value, "false") == 0) return WHEN_EVAL_FALSE;
        // A string literal alone is not a boolean condition.
        if (cond->node_type && cond->node_type->kind == TYPE_STRING)
            return WHEN_EVAL_ERROR;
        return atof(cond->value) != 0.0 ? WHEN_EVAL_TRUE : WHEN_EVAL_FALSE;
    }

    if (cond->type == AST_BINARY_EXPRESSION && cond->value &&
        cond->child_count >= 2) {
        ASTNode* l = cond->children[0];
        ASTNode* r = cond->children[1];

        // Logical connectives compose sub-conditions.
        if (strcmp(cond->value, "&&") == 0) {
            WhenEvalResult a = when_eval_condition(l);
            WhenEvalResult b = when_eval_condition(r);
            if (a == WHEN_EVAL_ERROR || b == WHEN_EVAL_ERROR) return WHEN_EVAL_ERROR;
            return (a == WHEN_EVAL_TRUE && b == WHEN_EVAL_TRUE)
                       ? WHEN_EVAL_TRUE : WHEN_EVAL_FALSE;
        }
        if (strcmp(cond->value, "||") == 0) {
            WhenEvalResult a = when_eval_condition(l);
            WhenEvalResult b = when_eval_condition(r);
            if (a == WHEN_EVAL_ERROR || b == WHEN_EVAL_ERROR) return WHEN_EVAL_ERROR;
            return (a == WHEN_EVAL_TRUE || b == WHEN_EVAL_TRUE)
                       ? WHEN_EVAL_TRUE : WHEN_EVAL_FALSE;
        }

        // String equality/inequality. Each side is either `target.os`/
        // `target.arch` or a string literal; both must resolve to a string.
        int is_eq = strcmp(cond->value, "==") == 0;
        int is_ne = strcmp(cond->value, "!=") == 0;
        if (is_eq || is_ne) {
            const char* ls = when_target_field_value(l);
            if (!ls && l->type == AST_LITERAL && l->node_type &&
                l->node_type->kind == TYPE_STRING) ls = l->value;
            const char* rs = when_target_field_value(r);
            if (!rs && r->type == AST_LITERAL && r->node_type &&
                r->node_type->kind == TYPE_STRING) rs = r->value;
            if (ls && rs) {
                int equal = strcmp(ls, rs) == 0;
                int truth = is_eq ? equal : !equal;
                return truth ? WHEN_EVAL_TRUE : WHEN_EVAL_FALSE;
            }
            // Fall back to numeric/bool equality on two constant literals.
            int l_truthy = 0, r_truthy = 0;
            if (is_constant_condition(l, &l_truthy) &&
                is_constant_condition(r, &r_truthy)) {
                int equal = (l_truthy == r_truthy);
                int truth = is_eq ? equal : !equal;
                return truth ? WHEN_EVAL_TRUE : WHEN_EVAL_FALSE;
            }
            return WHEN_EVAL_ERROR;
        }
    }

    return WHEN_EVAL_ERROR;
}

// Tracks whether any `when` failed to resolve, so the driver can fail the
// build with a non-zero status instead of silently dropping code.
static int g_when_error_count = 0;

// Replace the `when` child at parent->children[idx] with the children of its
// selected arm (an AST_BLOCK), spliced in place. Splicing the arm's children
// (rather than nesting the AST_BLOCK) keeps top-level externs/imports at top
// level and avoids introducing a spurious C scope around a statement arm's
// locals — the arm braces are a compile-time grouping, not a runtime block.
// Frees the `when` node and the discarded arm. Returns the number of nodes
// that now occupy the slot (the arm's child count), so the caller can
// continue scanning from the right place.
static int splice_when_selected_arm(ASTNode* parent, int idx, ASTNode* selected_arm) {
    ASTNode* when_node = parent->children[idx];

    // Detach the selected arm so freeing the `when` node doesn't free it.
    int n = selected_arm ? selected_arm->child_count : 0;
    ASTNode** spliced = NULL;
    if (n > 0) {
        spliced = (ASTNode**)malloc(sizeof(ASTNode*) * (size_t)n);
        for (int i = 0; i < n; i++) {
            spliced[i] = selected_arm->children[i];
            selected_arm->children[i] = NULL;  // transfer ownership
        }
        selected_arm->child_count = 0;
    }

    // Free the entire `when` subtree (condition + both arms; the selected
    // arm's children were transferred out above, so they survive).
    free_ast_node(when_node);

    // Rebuild parent->children with the spliced nodes in place of slot idx.
    int old_count = parent->child_count;
    int new_count = old_count - 1 + n;
    ASTNode** rebuilt = (ASTNode**)malloc(sizeof(ASTNode*) * (size_t)(new_count > 0 ? new_count : 1));
    int w = 0;
    for (int i = 0; i < old_count; i++) {
        if (i == idx) {
            for (int j = 0; j < n; j++) rebuilt[w++] = spliced[j];
        } else {
            rebuilt[w++] = parent->children[i];
        }
    }
    free(parent->children);
    free(spliced);
    parent->children = rebuilt;
    parent->child_capacity = 0;
    parent->child_count = new_count;
    return n;
}

// Recursively resolve every `when` statement in the subtree rooted at `node`,
// scanning the children of each node so a `when` can be replaced in place by
// its selected arm's contents. Runs before typecheck; the unselected arm is
// freed and never seen by later phases.
static void resolve_when_in_children(ASTNode* node) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* child = node->children[i];
        if (child && child->type == AST_WHEN_STATEMENT && child->child_count >= 2) {
            ASTNode* cond = child->children[0];
            WhenEvalResult r = when_eval_condition(cond);
            if (r == WHEN_EVAL_ERROR) {
                g_when_error_count++;
                /* Through the error system, against the file the `when` is
                 * in: an imported module's `when` is resolved when the module
                 * is parsed (#2275), and the error must name that file and
                 * fail the build like any other of its errors. */
                AetherError e = {
                    child->source_file, NULL, child->line, child->column,
                    "`when` condition is not a compile-time constant",
                    "use target.os == \"<os>\", target.os != \"<os>\", "
                    "target.arch == \"<arch>\", target.platform == \"<platform>\", "
                    "a bool literal, or those "
                    "combined with && / || / !",
                    NULL, AETHER_ERR_TYPE_MISMATCH
                };
                aether_error_report(&e);
                // Leave the node in place but neutralise it so we don't
                // descend into a half-built arm; it won't survive anyway
                // because the build fails. Skip it.
                continue;
            }
            ASTNode* selected = NULL;
            if (r == WHEN_EVAL_TRUE) {
                selected = child->children[1];
            } else if (child->child_count >= 3) {
                selected = child->children[2];
            }
            // Resolve any nested `when`s inside the selected arm first, so
            // the spliced-in nodes are already fully resolved.
            resolve_when_in_children(selected);
            int spliced = splice_when_selected_arm(node, i, selected);
            // Re-examine the slot we just filled (the first spliced node may
            // itself be a `when` from an `else when` chain wrapper).
            i += spliced - 1;
            if (i < -1) i = -1;
            continue;
        }
        resolve_when_in_children(child);
    }
}

// Public entry: resolve all compile-time `when` statements in `program`.
// Returns 0 on success, non-zero if any `when` condition was not a
// compile-time constant (the driver then aborts the build).
int resolve_when_statements(ASTNode* program) {
    g_when_error_count = 0;
    resolve_when_in_children(program);
    return g_when_error_count;
}

// Dead code elimination
ASTNode* optimize_dead_code(ASTNode* node) {
    if (!node) return NULL;

    // If statement with constant condition
    if (node->type == AST_IF_STATEMENT && node->child_count >= 2) {
        ASTNode* condition = node->children[0];
        int truthy = 0;
        if (is_constant_condition(condition, &truthy)) {
            if (truthy) {
                // Condition is always true, replace with then-branch
                global_opt_stats.dead_code_removed++;
                ASTNode* then_branch = node->children[1];
                
                // Detach then-branch from parent
                for (int i = 1; i < node->child_count - 1; i++) {
                    node->children[i] = node->children[i + 1];
                }
                node->child_count--;
                
                // Free the original if node and return then-branch
                free(node->value);
                free_type(node->node_type);
                free(node->children);
                hoist_node_freed(node);
                free(node);
                
                return optimize_dead_code(then_branch);
            } else if (node->child_count >= 3) {
                // Condition is always false, replace with else-branch
                global_opt_stats.dead_code_removed++;
                ASTNode* else_branch = node->children[2];
                
                // Similar detachment and cleanup
                free(node->value);
                free_type(node->node_type);
                free(node->children);
                hoist_node_freed(node);
                free(node);
                
                return optimize_dead_code(else_branch);
            } else {
                // No else branch, remove entire if
                global_opt_stats.dead_code_removed++;
                free_ast_node(node);
                return NULL;
            }
        }
    }
    
    // While loop with constant false condition
    if (node->type == AST_WHILE_LOOP && node->child_count >= 1) {
        ASTNode* condition = node->children[0];
        int while_truthy = 0;
        if (is_constant_condition(condition, &while_truthy)) {
            if (!while_truthy) {
                // Loop never executes
                global_opt_stats.dead_code_removed++;
                free_ast_node(node);
                return NULL;
            }
        }
    }
    
    // Recursively optimize children. A child this pass removes leaves the
    // list; a slot the parser left empty keeps its place, since a node may
    // read its children by position: `for (;;)` is a loop with no init,
    // condition or step, and closing those gaps made its body the init.
    int new_count = 0;
    for (int i = 0; i < node->child_count; i++) {
        if (!node->children[i]) {
            node->children[new_count++] = NULL;
            continue;
        }
        ASTNode* optimized = optimize_dead_code(node->children[i]);
        if (optimized) {
            node->children[new_count++] = optimized;
        }
    }
    node->child_count = new_count;
    
    return node;
}

// Tail call optimization helper: check if call is in tail position
static int is_tail_call(ASTNode* function, ASTNode* call) {
    if (!call || call->type != AST_FUNCTION_CALL) return 0;
    if (!call->value || !function->value) return 0;
    
    // Check if calling the same function
    return strcmp(call->value, function->value) == 0;
}

// Tail call optimization
ASTNode* optimize_tail_calls(ASTNode* node) {
    if (!node) return NULL;
    
    // Look for function definitions
    if (node->type == AST_FUNCTION_DEFINITION && node->child_count > 0) {
        // Find return statements in the function body
        ASTNode* body = NULL;
        for (int i = 0; i < node->child_count; i++) {
            if (node->children[i] && node->children[i]->type == AST_BLOCK) {
                body = node->children[i];
                break;
            }
        }
        
        if (body && body->child_count > 0) {
            // Check last statement for tail call
            ASTNode* last_stmt = body->children[body->child_count - 1];
            if (!last_stmt) goto recurse_children;

            if (last_stmt->type == AST_RETURN_STATEMENT &&
                last_stmt->child_count > 0 &&
                is_tail_call(node, last_stmt->children[0])) {
                
                global_opt_stats.tail_calls_detected++;
                // GCC/Clang optimize tail calls into loops at -O2.
                // ae build uses -O2, so no source-level transformation needed.
            }
        }
    }
    
recurse_children:
    // Recursively optimize children
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i]) {
            node->children[i] = optimize_tail_calls(node->children[i]);
        }
    }

    return node;
}

// Apply all optimizations
ASTNode* optimize_ast(ASTNode* node) {
    if (!node) return NULL;

    g_opt_program = node;
    g_shadow_memo_count = 0;
    reset_optimization_stats();
    
    // Apply optimizations in order
    node = optimize_constant_folding(node);
    node = optimize_dead_code(node);
    node = optimize_tail_calls(node);
    
    return node;
}

