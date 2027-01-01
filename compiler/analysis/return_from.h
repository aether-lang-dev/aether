/* `return E from f`: a return that leaves several functions at once.
 *
 * E becomes the result of the innermost active call of `f`, and every
 * function between the `return` and that call is left as one that failed.
 * Nothing unwinds the stack: each function on such a path takes one hidden
 * parameter, the address of a slot in f's own frame, and looks at it after
 * every call that may have filled it. That is sound only when each such call
 * is made inside a call of f, which is what this pass proves.
 *
 * For a function h, Need(h) is the set of functions h may return from:
 *   - a `return E from f` in h adds f;
 *   - a direct call in h of k adds Need(k) without k itself, whose call
 *     catches what is returned from k below it;
 *   - an immediate trailing or builder block is part of the function around
 *     it, as its `return`s are.
 * Need is the least fixed point over the call graph, so recursion needs no
 * rule of its own. Whatever starts a call path of its own, or is called by
 * code that does not look at the slot, must need nothing: main, an actor's
 * handlers, a module-level initializer, a closure, a quote, a `defer`, a
 * guard or a contract, a function used as a value, an export.
 */

#ifndef AETHER_RETURN_FROM_H
#define AETHER_RETURN_FROM_H

#include "../ast.h"

/* The hidden parameter, and argument, a slot of function `f` goes by. */
#define RETURN_FROM_SLOT "_ae_from_"

/* Does `program` hold a `return ... from`? */
int return_from_used(ASTNode* program);

/* Reports every call that may return from a function it is not inside a call
 * of. Returns the number of errors. Keeps what it found for the queries
 * below, until it is next asked. */
int check_return_from(ASTNode* program);

/* Gives every function that needs a slot its parameter, and every call of
 * one the argument. The last thing done to a checked program. */
void lower_return_from(ASTNode* program);

/* Is there a `return ... from` the function named `name`? */
int return_from_is_target(const char* name);
/* May the function named `name` be left by a return from another? */
int return_from_leaves(const char* name);

/* For each function of the program's own file that is returned from, a line
 * on `stderr` naming the functions that return through it (`ae check`). */
void return_from_report(ASTNode* program);

#endif
