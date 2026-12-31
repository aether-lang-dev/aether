#ifndef AETHER_QUOTE_ANALYSIS_H
#define AETHER_QUOTE_ANALYSIS_H

/* `f(args) quote |a: T| { body }` (docs/quote.md).
 *
 * The type checker checks a quote's body as a closure's, then hands it here:
 * quote_lower() rejects what version 1 of the tree cannot hold, lowers the
 * typed body to the tree it stands for (QNode, kinds as std.quote numbers
 * them), and records the outer variables the body reads (its captures). The
 * body is then taken off the AST so no later pass reads the quoted
 * statements as code to run. Codegen promotes each capture to a shared cell
 * and emits one builder per quote (quote_emit_builder) that rebuilds this
 * tree at run time through std.quote's runtime. */

#include <stdio.h>
#include <stdint.h>
#include "../ast.h"
#include "../aether_error.h"

struct SymbolTable;

/* Node kinds, version 1: std/quote/module.ae's constants, the same numbers.
 * Kinds are added, never removed or renumbered. */
enum {
    QK_BLOCK = 1, QK_LET, QK_ASSIGN, QK_RETURN, QK_IF, QK_WHILE, QK_FOR,
    QK_BREAK, QK_CONTINUE, QK_EXPR, QK_LIT, QK_LOCAL, QK_CAPTURE, QK_UNARY,
    QK_BINARY, QK_CHOOSE, QK_CALL, QK_FIELD, QK_INDEX, QK_MAKE, QK_FIELD_VALUE,
    /* version 2 */
    QK_HELPER_CALL,
    /* version 3 */
    QK_CAST,
    QK_LAST = QK_CAST
};

/* What each hash starts from: the format version when it was fixed. It does
 * not follow std.quote's VERSION: a tree with a node of a later version has
 * its kind in the hash, and one without is the tree it was, so what a back
 * end made from it and stored under its hash stays good. */
#define QUOTE_HASH_SEED 2

typedef struct QNode {
    int kind;
    const char* type;   /* the checker's type, as Aether spells it; "" for a statement */
    const char* name;
    const char* op;
    const char* lit;
    int line;
    struct QNode** kids;
    int nkids;
    int capkids;
} QNode;

typedef struct QCapture {
    const char* name;
    const char* type;   /* as written: "vec2" */
    const char* base;   /* what the typed getters read it as: "f32x4" */
    Type* var_type;     /* the variable's type, for codegen's cell release */
    int global;         /* a program-level `var`: its cell is the global itself,
                         * never promoted, retained or released */
} QCapture;

/* A @quotable function: an ordinary Aether function whose body is also a
 * tree, so a quote can call it and a back end can emit it as a function of
 * its own (a GLSL function). Lowered once, after type checking. */
typedef struct QHelper {
    ASTNode* def;          /* the function definition */
    /* Its name in a tree (HELPER_CALL, quote.function_name) and in the
     * hash: a module's helper is its module's full path, dots as
     * underscores, then the function (`ae3d_shaders_sky_oct_decode`); the
     * program's own is its name. The same in every program, unlike the
     * merged C name, whose prefix depends on what else the program loads
     * (#2209). */
    const char* name;
    const char* c_name;    /* as declared after merging: what a call names */
    const char* ret;       /* its return type, as the tree spells types */
    const char** param_names;
    const char** param_types;
    int nparams;
    QNode* body;
    struct QHelper** callees;   /* the @quotable functions its body calls */
    int ncallees;
    int capcallees;
    int lowered;           /* 1 once lowered, -1 when lowering reported errors */
    int mark;              /* the recursion check's DFS state */
    /* #4138: a helper a binary package carried, in the form it came in
     * (quote_export_tree's record of this one helper); NULL for one lowered
     * from this program's source. Such a helper comes lowered, and `def` is
     * the package stub's declaration a call names, or NULL for one the
     * package does not export (reached only through its callers). */
    const char* carried;
} QHelper;

typedef struct QuoteInfo {
    ASTNode* node;
    const char* source;   /* "file:line" */
    QNode* body;
    const char** param_names;
    const char** param_types;
    int nparams;
    QCapture* caps;
    int ncaps;
    uint64_t hash;
    /* The @quotable functions its body calls; after quote_finish, every one
     * it reaches, callees before their callers. */
    QHelper** helpers;
    int nhelpers;
    /* Set by codegen: the scope the quote is written in, as closure
     * discovery names scopes (a function, "main", a closure's). */
    const char* scope;
} QuoteInfo;

/* Check and lower the quote whose body the type checker has just checked.
 * `outer` is the scope the quote is written in (its captures resolve
 * there). Reports each construct outside the v1 subset as an error through
 * `report` and returns the number reported; on 0 the quote is in the table
 * and its node's `value` names its index. */
typedef void (*QuoteErrorFn)(const char* message, const char* hint, int line,
                             int column, AetherErrorCode code);
int quote_lower(ASTNode* quote, struct SymbolTable* outer, const char* file,
                QuoteErrorFn report);

int quote_count(void);
QuoteInfo* quote_at(int index);
/* The quote an AST_QUOTE node was lowered to, or NULL. */
QuoteInfo* quote_of(ASTNode* node);
/* Forget every quote (a new compilation). */
void quote_reset(void);

/* @quotable functions (version 2). The type checker registers each one
 * before it checks the program (quote_register_helper), lowers each after
 * (quote_lower_helper, with its own file as the current one), then calls
 * quote_check_recursion and quote_finish, which gives every quote the
 * helpers it reaches and its final hash. */
void quote_register_helper(ASTNode* def);
int quote_helper_count(void);
QHelper* quote_helper_at(int index);
int quote_lower_helper(QHelper* h, struct SymbolTable* global, QuoteErrorFn report);
int quote_check_recursion(QuoteErrorFn report);
void quote_finish(void);

/* #4138: a @quotable function a binary package exports. A quote in the
 * importer must get the tree a source build gives it, so the library's
 * catalog carries each such function's tree with every helper it reaches.
 *
 * quote_export_tree: for the definition of a lowered @quotable function, the
 * text the catalog carries (hex, so it sits in a C or an Aether literal as
 * it is), malloc'd; NULL for any other function.
 *
 * quote_import_package_tree: the package stub `ae` writes declares each
 * export's tree as `const __aeq_<name> = "<hex>"` beside it. For such a
 * top-level declaration of `program`, the helpers its tree holds are
 * registered, the export's own one named by the stub's declaration, so a
 * quote's call of it is a HELPER_CALL with the same tree, helpers and hash
 * as from source. Called where the program's own @quotable functions are
 * registered, with the declaration's file the current one; any other
 * declaration is left alone. Reports a tree it cannot take (E0806) and
 * returns how many it reported. */
char* quote_export_tree(ASTNode* def);
int quote_import_package_tree(ASTNode* program, ASTNode* decl, QuoteErrorFn report);
/* Which files are stubs `ae` wrote for a binary import: only a declaration
 * from one carries a package's tree. A source module's `__aeq_` const is
 * the program's own, never a tree. With no filter set, none is taken. */
void quote_set_stub_file_filter(int (*is_stub_file)(const char* path));

/* The name a type is spelled with in the tree: a distinct type's own name
 * ("vec2"), a struct's, a lane type's ("f32x4"), else the scalar's. */
const char* quote_type_name(Type* t);

/* Is `t` std.quote's Tree, the type a function receiving a quote takes? */
int quote_is_tree_type(Type* t);

/* Emit `static void* _quote_build_<index>(void** _cells)`: it builds the
 * tree, taking a reference to each capture's cell (_cells[i], in caps
 * order) and naming `release_fns[i]` to give it back. */
void quote_emit_builder(FILE* out, int index, const char* const* release_fns);
/* The prototypes of the std.quote constructors the builders call. */
void quote_emit_prototypes(FILE* out);

#endif
