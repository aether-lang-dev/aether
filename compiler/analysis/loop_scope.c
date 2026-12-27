/* Each element loop's variable, a variable of its own. See loop_scope.h. */
#include "loop_scope.h"
#include "../aether_module.h"
#include "../aether_strmap.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The variable a node names, or NULL. A struct literal's or a pattern's
 * field is an AST_ASSIGNMENT, a message's an AST_FIELD_INIT, a named
 * argument an AST_NAMED_ARG: names of another kind, none of them here. */
static const char* names_variable(const ASTNode* n) {
    switch (n->type) {
        case AST_IDENTIFIER:
        case AST_VARIABLE_DECLARATION:
        case AST_CONST_DECLARATION:
        case AST_STATE_DECLARATION:
        case AST_COMPOUND_ASSIGNMENT:
        case AST_PATTERN_VARIABLE:
        case AST_CLOSURE_PARAM:
        case AST_CATCH_CLAUSE:
        case AST_FUNCTION_CALL:
            return n->value;
        default:
            return NULL;
    }
}

/* Does `text` name `name`: 1 as it stands, 2 as what comes before a dot
 * (`x.len()` is a call of "x.len")? */
static int names(const char* text, const char* name) {
    size_t n = strlen(name);
    if (!text || strncmp(text, name, n) != 0) return 0;
    return text[n] == '\0' ? 1 : text[n] == '.' ? 2 : 0;
}

/* How often each name is used, a dotted one counted for its first part. */
static void count_names(const ASTNode* n, StrMap* uses) {
    if (!n || n->type == AST_OFFSETOF) return;
    const char* name = names_variable(n);
    if (name) {
        size_t len = strcspn(name, ".");
        char* key = (char*)malloc(len + 1);
        if (key) {
            memcpy(key, name, len);
            key[len] = '\0';
            intptr_t had = (intptr_t)strmap_get(uses, key);
            strmap_put(uses, key, (void*)(had + 1));
            free(key);
        }
    }
    for (int i = 0; i < n->child_count; i++) count_names(n->children[i], uses);
}

typedef struct {
    StrMap uses;               /* in the function, actor or `main` looked at */
    const StrMap* globals;     /* the program's own `var`s and constants */
    const StrMap* functions;   /* the names of its functions */
    const StrMap* aliases;     /* an import's last part, `import m as x`'s x */
    int glob;                  /* `import m (*)`: functions not listed here */
} LoopScope;

/* Is `name` a module here: one that is loaded, or an import's alias? */
static int is_namespace(const char* name, const LoopScope* s) {
    return strmap_has(s->aliases, name) || module_find_by_namespace(name) != NULL;
}

/* The loop `name` belongs to: its variable's declaration, whose initializer
 * reads the collection and so is outside the variable's scope, and the
 * statements after it in the body. Counts the uses in it. -1 when the name
 * may stand for something else there, which the checker decides later and by
 * the name as written: a function `x` of the program's called as `x()`, a
 * module `x` in `x.f()`, and what a quote names. */
static int uses_in(const ASTNode* n, const char* name, const LoopScope* s) {
    if (!n || n->type == AST_OFFSETOF) return 0;
    if (n->type == AST_QUOTE) return -1;
    int total = 0;
    int how = names(names_variable(n), name);
    if (how) {
        if (how == 1 && n->type == AST_FUNCTION_CALL &&
            (s->glob || strmap_has(s->functions, name))) return -1;
        if (how == 2 && is_namespace(name, s)) return -1;
        total = 1;
    }
    if (n->type == AST_MEMBER_ACCESS && n->child_count > 0 && n->children[0] &&
        n->children[0]->type == AST_IDENTIFIER && names(n->children[0]->value, name) == 1 &&
        is_namespace(name, s))
        return -1;
    for (int i = 0; i < n->child_count; i++) {
        int k = uses_in(n->children[i], name, s);
        if (k < 0) return -1;
        total += k;
    }
    return total;
}

static void rename_node(ASTNode* n, const char* name, const char* to) {
    if (!names(names_variable(n), name)) return;
    const char* rest = n->value + strlen(name);
    size_t cap = strlen(to) + strlen(rest) + 1;
    char* made = (char*)malloc(cap);
    if (!made) return;
    snprintf(made, cap, "%s%s", to, rest);
    if (n->type == AST_IDENTIFIER && !*rest && !n->source_name) {
        n->source_name = n->value;   /* for a contract's message (#4194) */
    } else {
        free(n->value);
    }
    n->value = made;
}

static void rename_uses(ASTNode* n, const char* name, const char* to) {
    if (!n || n->type == AST_OFFSETOF) return;
    rename_node(n, name, to);
    for (int i = 0; i < n->child_count; i++) rename_uses(n->children[i], name, to);
}

static void scope_loops(ASTNode* n, LoopScope* s) {
    if (!n) return;
    for (int i = 0; i < n->child_count; i++) scope_loops(n->children[i], s);   /* inner loops first */
    if (n->type != AST_BLOCK || n->child_count == 0) return;
    ASTNode* var = n->children[0];
    if (!var || var->type != AST_VARIABLE_DECLARATION || !var->value ||
        !annotation_has_marker(var->annotation, "for_in_elem") || strcmp(var->value, "_") == 0)
        return;

    int inside = 1;
    for (int i = 1; i < n->child_count; i++) {
        int k = uses_in(n->children[i], var->value, s);
        if (k < 0) return;
        inside += k;
    }
    int all = (int)(intptr_t)strmap_get(&s->uses, var->value);
    if (all <= inside && !strmap_has(s->globals, var->value)) return;

    static int made = 0;
    size_t cap = strlen(var->value) + sizeof(LOOP_SCOPE_MARK) + 16;
    char* to = (char*)malloc(cap);
    char* name = strdup(var->value);
    if (to && name) {
        snprintf(to, cap, "%s" LOOP_SCOPE_MARK "%d", name, made++);
        strmap_put(&s->uses, name, (void*)(intptr_t)(all - inside));
        rename_node(var, name, to);
        for (int i = 1; i < n->child_count; i++) rename_uses(n->children[i], name, to);
    }
    free(to);
    free(name);
}

void loop_scope_pass(ASTNode* program) {
    if (!program) return;
    StrMap globals = {0}, functions = {0}, aliases = {0};
    int glob = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        if (!d || !d->value) continue;
        if (d->type == AST_IMPORT_STATEMENT) {
            const char* dot = strrchr(d->value, '.');
            strmap_put(&aliases, dot ? dot + 1 : d->value, d);
            if (d->annotation && strcmp(d->annotation, "glob_import") == 0) glob = 1;
            for (int k = 0; k < d->child_count; k++) {
                ASTNode* c = d->children[k];
                if (!c || !c->value) continue;
                int alias = c->annotation && strcmp(c->annotation, "module_alias") == 0;
                strmap_put(alias ? &aliases : &functions, c->value, c);
                /* `import m (f as g)`: the name used here is g. */
                if (!alias && c->annotation && strncmp(c->annotation, "select_alias:", 13) == 0)
                    strmap_put(&functions, c->annotation + 13, c);
            }
            continue;
        }
        if (d->type == AST_CONST_DECLARATION || d->type == AST_VARIABLE_DECLARATION)
            strmap_put(&globals, d->value, d);
        else if (d->type == AST_FUNCTION_DEFINITION || d->type == AST_BUILDER_FUNCTION ||
                 d->type == AST_EXTERN_FUNCTION)
            strmap_put(&functions, d->value, d);
    }
    for (int i = 0; i < program->child_count; i++) {
        LoopScope s = { {0}, &globals, &functions, &aliases, glob };
        count_names(program->children[i], &s.uses);
        scope_loops(program->children[i], &s);
        strmap_free(&s.uses);
    }
    strmap_free(&globals);
    strmap_free(&functions);
    strmap_free(&aliases);
}
