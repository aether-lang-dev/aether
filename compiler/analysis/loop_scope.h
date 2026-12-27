#ifndef AETHER_LOOP_SCOPE_H
#define AETHER_LOOP_SCOPE_H

#include "../ast.h"

/* The variable of `for x in xs` is the loop's own: a new one of the
 * element's type, whatever else its function calls `x`. The passes after
 * this one key a local by its name for the whole function, so where the name
 * is used outside the loop as well, the loop's variable and every use of it
 * in the body get a name of their own, `x__aefi3`. A diagnostic shows it as
 * it was written (loop_scope_written). A name used by one loop alone is left
 * as it is. */
void loop_scope_pass(ASTNode* program);

/* `text` with each name the pass made put back as it was written: a fresh
 * string, or NULL when there is none in it. In aether_error.c, which prints
 * it and which some tools link without the checker. */
char* loop_scope_written(const char* text);

/* What the pass puts between a name and its number. */
#define LOOP_SCOPE_MARK "__aefi"

#endif
