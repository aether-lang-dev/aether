/* `return E from f`. See return_from.h. */

#include "return_from.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aether_error.h"
#include "../aether_module.h"
#include "../aether_strmap.h"
#include "typechecker.h"

/* What the calls in a piece of code are made by. */
typedef enum {
    BY_FUNCTION,        /* a function: its callers are checked instead */
    BY_MAIN,
    BY_ACTOR,
    BY_MODULE,          /* an initializer at module level */
    BY_CLOSURE,
    BY_QUOTE,
    BY_DEFER,
    BY_CLAUSE           /* a guard, a `requires` or an `ensures` */
} ByKind;

/* One way a target gets into a Need: the `return ... from` itself, or the
 * call it comes through. */
typedef struct {
    int target;         /* an index into g_rf.fns */
    ASTNode* at;
    int through;        /* the function called, or -1 */
} Need;

typedef struct {
    int callee;
    ASTNode* at;
} Call;

typedef struct {
    ByKind kind;
    ASTNode* def;       /* a function's first definition; else the code */
    ASTNode* in;        /* the definition the code is written in, or NULL */
    Need* needs;
    int nneeds, cap_needs;
    Call* calls;
    int ncalls, cap_calls;
    int* callers;       /* the functions and the rest that call it */
    int ncallers, cap_callers;
    int is_target;
    int queued;
} Fn;

static struct {
    ASTNode* program;
    Fn* fns;
    int n, cap;
    StrMap by_name;     /* a function's name -> its index + 1 */
    int errors;
    int report;
} g_rf;

#define GROW(arr, n, cap) do { \
        if ((n) == (cap)) { \
            (cap) = (cap) ? (cap) * 2 : 4; \
            (arr) = aether_xrealloc((arr), sizeof(*(arr)) * (size_t)(cap)); \
        } } while (0)

static void rf_reset(void) {
    for (int i = 0; i < g_rf.n; i++) {
        free(g_rf.fns[i].needs);
        free(g_rf.fns[i].calls);
        free(g_rf.fns[i].callers);
    }
    free(g_rf.fns);
    strmap_free(&g_rf.by_name);
    memset(&g_rf, 0, sizeof(g_rf));
}

static int is_function(const ASTNode* d) {
    return d && (d->type == AST_FUNCTION_DEFINITION || d->type == AST_BUILDER_FUNCTION) && d->value;
}

static ASTNode* unwrapped(ASTNode* d) {
    return d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0 ? d->children[0] : d;
}

int return_from_used(ASTNode* n) {
    if (!n) return 0;
    if (n->type == AST_RETURN_FROM) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (return_from_used(n->children[i])) return 1;
    return 0;
}

static int fn_add(ByKind kind, ASTNode* def, ASTNode* in) {
    GROW(g_rf.fns, g_rf.n, g_rf.cap);
    Fn* f = &g_rf.fns[g_rf.n];
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->def = def;
    f->in = in;
    return g_rf.n++;
}

static int fn_named(const char* name) {
    return name ? (int)(intptr_t)strmap_get(&g_rf.by_name, name) - 1 : -1;
}

/* Is the closure at child `i` of `call` the block the call runs itself, in
 * the function around it? One given where `def` declares a `fn` parameter is
 * a closure like any other (codegen's trailing_dsl_block). */
static int block_runs_here(const ASTNode* call, int i, const ASTNode* def) {
    const ASTNode* c = call->children[i];
    if (!ast_is_trailing_block(c)) return 0;
    int at = 0;
    for (int k = 0; def && k < def->child_count; k++) {
        const ASTNode* p = def->children[k];
        if (!p || p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK) continue;
        if (at++ == i) return !(p->node_type && p->node_type->kind == TYPE_FUNCTION);
    }
    return 1;
}

static void need_add(int fn, int target, ASTNode* at, int through) {
    Fn* f = &g_rf.fns[fn];
    for (int i = 0; i < f->nneeds; i++)
        if (f->needs[i].target == target) return;
    GROW(f->needs, f->nneeds, f->cap_needs);
    Need one = { target, at, through };
    f->needs[f->nneeds++] = one;
}

static void rf_error(ASTNode* at, const char* msg, const char* note, const char* help) {
    AetherError e = { at->source_file, NULL, at->line, at->column, msg, help, note,
                      AETHER_ERR_RETURN_FROM };
    aether_error_report(&e);
    g_rf.errors++;
}

/* Reads the code `n`, which `fn` runs, written in the definition `in`. */
static void collect(int fn, ASTNode* n, ASTNode* in) {
    if (!n) return;
    switch (n->type) {
        case AST_RETURN_FROM: {
            int t = fn_named(n->value);
            if (t >= 0) {
                g_rf.fns[t].is_target = 1;
                need_add(fn, t, n, -1);
            }
            break;
        }
        case AST_CLOSURE:
            fn = fn_add(BY_CLOSURE, n, in);
            break;
        case AST_QUOTE:
            fn = fn_add(BY_QUOTE, n, in);
            break;
        case AST_DEFER_STATEMENT:
            fn = fn_add(BY_DEFER, n, in);
            break;
        case AST_GUARD_CLAUSE: case AST_REQUIRES_CLAUSE: case AST_ENSURES_CLAUSE:
            fn = fn_add(BY_CLAUSE, n, in);
            break;
        case AST_FUNCTION_CALL: {
            ASTNode* def = typecheck_direct_callee(g_rf.program, in, n);
            int callee = def ? fn_named(def->value) : -1;
            if (callee >= 0) {
                Fn* f = &g_rf.fns[fn];
                GROW(f->calls, f->ncalls, f->cap_calls);
                Call c = { callee, n };
                f->calls[f->ncalls++] = c;
            }
            for (int i = 0; i < n->child_count; i++) {
                ASTNode* c = n->children[i];
                if (c && block_runs_here(n, i, def)) {
                    for (int k = 0; k < c->child_count; k++) collect(fn, c->children[k], in);
                } else {
                    collect(fn, c, in);
                }
            }
            return;
        }
        default:
            break;
    }
    for (int i = 0; i < n->child_count; i++) collect(fn, n->children[i], in);
}

/* The functions of the program, then the code of each and of everything else
 * that runs: main, the actors, what a module-level declaration evaluates. */
static void collect_program(ASTNode* program) {
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = unwrapped(program->children[i]);
        if (is_function(d) && fn_named(d->value) < 0) {
            int f = fn_add(BY_FUNCTION, d, d);
            strmap_put(&g_rf.by_name, d->value, (void*)(intptr_t)(f + 1));
        }
    }
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = unwrapped(program->children[i]);
        if (!d) continue;
        if (is_function(d)) {
            int f = fn_named(d->value);
            for (int k = 0; k < d->child_count; k++) {
                ASTNode* c = d->children[k];
                /* A default argument is its caller's, filled in there. */
                if (c && (c->type == AST_BLOCK || c->type == AST_GUARD_CLAUSE ||
                          c->type == AST_REQUIRES_CLAUSE || c->type == AST_ENSURES_CLAUSE ||
                          k == d->child_count - 1))
                    collect(f, c, d);
            }
        } else {
            ByKind kind = d->type == AST_MAIN_FUNCTION ? BY_MAIN
                          : d->type == AST_ACTOR_DEFINITION ? BY_ACTOR : BY_MODULE;
            collect(fn_add(kind, d, NULL), d, d);
        }
    }
}

/* Need, by a worklist: what a function needs its callers need too, unless
 * the call is one of the function that is returned from. */
static void solve(void) {
    int* work = aether_xrealloc(NULL, sizeof(int) * (size_t)(g_rf.n + 1));
    int nwork = 0;
    for (int i = 0; i < g_rf.n; i++) {
        for (int c = 0; c < g_rf.fns[i].ncalls; c++) {
            Fn* k = &g_rf.fns[g_rf.fns[i].calls[c].callee];
            if (k->ncallers > 0 && k->callers[k->ncallers - 1] == i) continue;
            GROW(k->callers, k->ncallers, k->cap_callers);
            k->callers[k->ncallers++] = i;
        }
        if (g_rf.fns[i].nneeds > 0 && g_rf.fns[i].kind == BY_FUNCTION) {
            g_rf.fns[i].queued = 1;
            work[nwork++] = i;
        }
    }
    while (nwork > 0) {
        int k = work[--nwork];
        g_rf.fns[k].queued = 0;
        for (int c = 0; c < g_rf.fns[k].ncallers; c++) {
            int h = g_rf.fns[k].callers[c];
            int had = g_rf.fns[h].nneeds;
            for (int i = 0; i < g_rf.fns[k].nneeds; i++) {
                int t = g_rf.fns[k].needs[i].target;
                if (t == h) continue;   /* caught here */
                ASTNode* at = NULL;
                for (int j = 0; j < g_rf.fns[h].ncalls && !at; j++)
                    if (g_rf.fns[h].calls[j].callee == k) at = g_rf.fns[h].calls[j].at;
                need_add(h, t, at, k);
            }
            if (g_rf.fns[h].nneeds > had && g_rf.fns[h].kind == BY_FUNCTION &&
                !g_rf.fns[h].queued) {
                g_rf.fns[h].queued = 1;
                work[nwork++] = h;
            }
        }
    }
    free(work);
}

static const char* shown(int fn) {
    char buf[200];
    return aether_intern(ast_source_name(g_rf.fns[fn].def, buf, sizeof(buf)));
}

static const Need* need_of(int fn, int target) {
    for (int i = 0; i < g_rf.fns[fn].nneeds; i++)
        if (g_rf.fns[fn].needs[i].target == target) return &g_rf.fns[fn].needs[i];
    return NULL;
}

/* The functions from `first` to the one holding the `return ... from
 * target`, `a -> b -> c`, and that return in *at. */
static const char* path_to(int first, int target, ASTNode** at) {
    const char* path = shown(first);
    const Need* n = need_of(first, target);
    /* A Need entered a set after the one it came from, so this ends. */
    while (n && n->through >= 0) {
        path = aether_internf("%s -> %s", path, shown(n->through));
        n = need_of(n->through, target);
    }
    *at = n ? n->at : NULL;
    return path;
}

static const char* place(ASTNode* at) {
    if (!at) return "";
    return at->source_file ? aether_internf(" (%s:%d)", at->source_file, at->line)
                           : aether_internf(" (line %d)", at->line);
}

static const char* const by_what[] = {
    "a function", "`main`", "an actor", "a module-level initializer", "a closure", "a quote",
    "a `defer`", "a guard or a contract"
};
static const char* const by_why[] = {
    "", "`main` starts the program's call path",
    "an actor's handler starts a call path of its own",
    "a module-level initializer runs outside every function",
    "a closure may be called from anywhere, and what calls it would not stop",
    "a quote's body runs outside this program",
    "a `defer` runs while a function is being left already",
    "a guard or a contract is evaluated as the function is entered or left"
};

/* The codes that start a call path and need something. */
static void check_roots(void) {
    for (int i = 0; i < g_rf.n; i++) {
        Fn* f = &g_rf.fns[i];
        if (f->kind == BY_FUNCTION) continue;
        for (int k = 0; k < f->nneeds; k++) {
            Need nd = f->needs[k];
            const char* t = shown(nd.target);
            if (nd.through < 0) {
                rf_error(nd.at, aether_internf("`return ... from %s` in %s", t, by_what[f->kind]),
                         by_why[f->kind],
                         aether_internf("return the error from here, and from '%s' where this "
                                        "gives it", t));
                continue;
            }
            ASTNode* at = NULL;
            const char* path = path_to(nd.through, nd.target, &at);
            const char* last = strrchr(path, ' ') ? strrchr(path, ' ') + 1 : path;
            const char* in = f->kind == BY_MAIN ? "main"
                             : f->kind == BY_ACTOR && f->def->value ? f->def->value
                             : f->in && is_function(f->in) ? shown(fn_named(f->in->value)) : NULL;
            rf_error(nd.at,
                     aether_internf("'%s' returns from '%s'%s, but this call is not inside a "
                                    "call of '%s'", last, t, place(at), t),
                     aether_internf("call path: %s%s%s; %s", in ? in : "", in ? " -> " : "", path,
                                    by_why[f->kind]),
                     aether_internf("call '%s' here, or give '%s' an error result", t,
                                    shown(nd.through)));
        }
    }
}

/* Does the body of `fn` bind `name` (a parameter, a local, a closure's)? */
static int binds(const ASTNode* n, const char* name) {
    if (!n) return 0;
    if ((n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE ||
         n->type == AST_CLOSURE_PARAM || n->type == AST_CONST_DECLARATION) &&
        n->value && strcmp(n->value, name) == 0)
        return 1;
    for (int i = 0; i < n->child_count; i++)
        if (binds(n->children[i], name)) return 1;
    return 0;
}

static const char* first_need(int fn) {
    return shown(g_rf.fns[fn].needs[0].target);
}

/* A function that needs something, named where it is not called. */
static void check_values(ASTNode* n, ASTNode* in) {
    if (!n) return;
    if (n->type == AST_IDENTIFIER && n->value) {
        int f = fn_named(n->value);
        if (f >= 0 && g_rf.fns[f].nneeds > 0 && g_rf.fns[f].kind == BY_FUNCTION &&
            ((n->annotation && strncmp(n->annotation, "fn_", 3) == 0) || !binds(in, n->value))) {
            rf_error(n, aether_internf("'%s' is used as a value, and it returns from '%s'",
                                       shown(f), first_need(f)),
                     "what calls it through the value does not know it may return further out",
                     aether_internf("give '%s' an error result", shown(f)));
        }
    }
    for (int i = 0; i < n->child_count; i++) check_values(n->children[i], in);
}

static int ends_in_underscore(const char* s) {
    size_t n = s ? strlen(s) : 0;
    return n > 0 && s[n - 1] == '_';
}

/* What a function that needs something may not be. */
static void check_functions(void) {
    for (int i = 0; i < g_rf.n; i++) {
        Fn* f = &g_rf.fns[i];
        if (f->kind != BY_FUNCTION || f->nneeds == 0) continue;
        ASTNode* d = f->def;
        const char* why = NULL;
        const char* help = aether_internf("give '%s' an error result", shown(i));
        AetherModule* m = d->origin_module ? module_find(d->origin_module) : NULL;
        if (d->annotation && strncmp(d->annotation, "c_callback:", 11) == 0) {
            why = "is a `@c_callback`, which C calls";
        } else if (annotation_has_marker(d->annotation, "varargs")) {
            why = "takes a variable argument list";
        } else if (m && m->export_count > 0) {
            const char* ns = module_namespace_of(m->name);
            size_t k = ns ? strlen(ns) : 0;
            const char* base = k && strncmp(d->value, ns, k) == 0 && d->value[k] == '_'
                               ? d->value + k + 1 : d->value;
            if (module_is_exported(m, base)) {
                why = "is exported";
                help = aether_internf("export '%s' instead, whose calls are all made here",
                                      first_need(i));
            }
        } else if (!d->origin_module && module_emits_lib() && !d->is_imported &&
                   !ends_in_underscore(ast_written_name(d))) {
            why = "is an export of this library";
            help = aether_internf("name it '%s_', which keeps it out of the library's interface",
                                  ast_written_name(d));
        }
        if (why)
            rf_error(d, aether_internf("'%s' %s, and it returns from '%s'", shown(i), why,
                                       first_need(i)),
                     "a caller outside this module does not know it may return further out", help);
    }
    /* A call from another module, whose path its own would be part of. */
    for (int i = 0; i < g_rf.n; i++) {
        Fn* f = &g_rf.fns[i];
        for (int c = 0; f->kind == BY_FUNCTION && c < f->ncalls; c++) {
            Fn* k = &g_rf.fns[f->calls[c].callee];
            const char* from = f->in ? f->in->origin_module : f->def->origin_module;
            const char* to = k->def->origin_module;
            if (k->nneeds == 0 || from == to || (from && to && strcmp(from, to) == 0)) continue;
            rf_error(f->calls[c].at,
                     aether_internf("'%s' returns from '%s', and is called from another module",
                                    shown(f->calls[c].callee), first_need(f->calls[c].callee)),
                     NULL, aether_internf("call '%s'", first_need(f->calls[c].callee)));
        }
    }
    /* Functions the compiler calls itself, which passes no slot. */
    for (int i = 0; i < g_rf.program->child_count; i++) {
        ASTNode* d = unwrapped(g_rf.program->children[i]);
        const char* name = NULL;
        const char* as = NULL;
        if (d && d->type == AST_BUILDER_FUNCTION && d->annotation) {
            name = d->annotation;
            as = "makes a builder's config";
        } else if (d && d->type == AST_DISTINCT_TYPE_DEF && d->annotation &&
                   strncmp(d->annotation, "owned_drop:", 11) == 0) {
            name = d->annotation + 11;
            as = "releases an owned type's values";
        }
        int f = fn_named(name);
        if (f >= 0 && g_rf.fns[f].nneeds > 0)
            rf_error(d, aether_internf("'%s' %s, and it returns from '%s'", shown(f), as,
                                       first_need(f)),
                     NULL, aether_internf("give '%s' an error result", shown(f)));
    }
}

int check_return_from(ASTNode* program) {
    rf_reset();
    if (!program || !return_from_used(program)) return 0;
    g_rf.program = program;
    strmap_init(&g_rf.by_name);
    collect_program(program);
    solve();
    check_roots();
    check_functions();
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type != AST_EXPORTS_LIST && d->type != AST_IMPORT_STATEMENT) check_values(d, d);
    }
    return g_rf.errors;
}

int return_from_is_target(const char* name) {
    int f = g_rf.n ? fn_named(name) : -1;
    return f >= 0 && g_rf.fns[f].is_target;
}

int return_from_leaves(const char* name) {
    int f = g_rf.n ? fn_named(name) : -1;
    return f >= 0 && g_rf.fns[f].nneeds > 0;
}

static void child_insert(ASTNode* n, int at, ASTNode* child) {
    add_child(n, child);
    for (int i = n->child_count - 1; i > at; i--) n->children[i] = n->children[i - 1];
    n->children[at] = child;
}

static ASTNode* slot_node(ASTNodeType type, int target, const ASTNode* at) {
    ASTNode* p = create_ast_node(type,
                                 aether_internf(RETURN_FROM_SLOT "%s", g_rf.fns[target].def->value),
                                 at->line, at->column);
    p->node_type = create_type(TYPE_PTR);
    return p;
}

void lower_return_from(ASTNode* program) {
    if (!program || g_rf.n == 0 || g_rf.program != program) return;
    /* The calls first: where a call's own block starts is told by the
     * parameters its function was written with. */
    for (int i = 0; i < g_rf.n; i++) {
        for (int c = 0; c < g_rf.fns[i].ncalls; c++) {
            ASTNode* call = g_rf.fns[i].calls[c].at;
            Fn* k = &g_rf.fns[g_rf.fns[i].calls[c].callee];
            int at = call->child_count;
            for (int a = 0; a < call->child_count && at == call->child_count; a++)
                if (call->children[a] && block_runs_here(call, a, k->def)) at = a;
            for (int j = 0; j < k->nneeds; j++) {
                child_insert(call, at++, slot_node(AST_IDENTIFIER, k->needs[j].target, call));
            }
        }
    }
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = unwrapped(program->children[i]);
        int f = is_function(d) ? fn_named(d->value) : -1;
        if (f < 0) continue;
        int at = 0;
        while (at < d->child_count - 1 && d->children[at] && d->children[at]->type != AST_BLOCK &&
               d->children[at]->type != AST_GUARD_CLAUSE &&
               d->children[at]->type != AST_REQUIRES_CLAUSE &&
               d->children[at]->type != AST_ENSURES_CLAUSE)
            at++;
        for (int j = 0; j < g_rf.fns[f].nneeds; j++) {
            child_insert(d, at++, slot_node(AST_PATTERN_VARIABLE, g_rf.fns[f].needs[j].target, d));
        }
    }
}

void return_from_report(ASTNode* program) {
    if (g_rf.n == 0 || g_rf.program != program) return;
    for (int t = 0; t < g_rf.n; t++) {
        if (!g_rf.fns[t].is_target || g_rf.fns[t].def->is_imported) continue;
        const char* who = "";
        for (int i = 0; i < g_rf.n; i++)
            if (i != t && g_rf.fns[i].kind == BY_FUNCTION && need_of(i, t))
                who = aether_internf("%s%s%s", who, *who ? ", " : "", shown(i));
        if (*who) fprintf(stderr, "note: '%s' is returned from by: %s\n", shown(t), who);
    }
}
