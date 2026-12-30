/* What an actor replies to a given request message.
 *
 * The type checker needs it to type `x = actor ? Request {}`, and codegen to
 * say what each reply carries and what each ask wants. They disagreed before
 * this existed: codegen resolved the reply and the type checker did not, so
 * the ask expression had the right C type and the variable receiving it was
 * declared `int`, and any non-int reply failed the C compile (#1537).
 *
 * The answer is the asked actor's own (#4295). It was the first reply any
 * actor of the program gave a message of that name, so with two actors
 * answering one request with an int and with a string, the string was read
 * as an int. Where the ask does not name its actor (a bare `actor_ref`), the
 * program's actors are asked in order, as before, and the runtime checks the
 * reply that comes against the type that was read here (aether_reply_take).
 */

#ifndef AETHER_ACTOR_REPLY_H
#define AETHER_ACTOR_REPLY_H

#include "../ast.h"

/* One `reply` of a handler. */
typedef struct {
    ASTNode*    stmt;     /* the AST_REPLY_STATEMENT */
    ASTNode*    actor;    /* the actor whose handler holds it */
    Type*       type;     /* the type of its value, borrowed; NULL if none is known */
    const char* field;    /* the reply message's field the value is in, or NULL */
    int         is_zero;  /* `null`, `none` or `[]`: the zero of any type */
} AetherReply;

/* Whom an ask asks. Both NULL: any actor of the program. */
typedef struct {
    ASTNode*    actor;      /* the actor its target's type names */
    const char* protocol;   /* or the protocol, which its actors implement */
} AetherAsked;

/* The type an ask of `request` yields, or NULL when it cannot be resolved: no
 * such handler, no reply, or a reply whose own type is still unknown.
 * Borrowed from `program`; clone before storing. `other`, when given, is
 * filled with the first reply of the actors asked that is not read whole as
 * that type (its `stmt` is NULL when there is none). */
Type* aether_reply_type(ASTNode* program, AetherAsked asked, const char* request,
                        AetherReply* first, AetherReply* other);

/* Calls `fn` for each reply of a receive arm's body, in source order. */
void aether_each_reply(ASTNode* program, ASTNode* actor, ASTNode* arm_body,
                       void (*fn)(const AetherReply* reply, void* ctx), void* ctx);

/* How the runtime tells the types of replies apart (AetherReplyValue). */
typedef enum {
    REPLY_KIND_ANY,       /* not known */
    REPLY_KIND_ZERO,      /* the zero of any type */
    REPLY_KIND_NUMBER,    /* converted to the number wanted */
    REPLY_KIND_PTR,       /* a bare pointer */
    REPLY_KIND_POINTER,   /* a pointer to what `name` says, a string among them */
    REPLY_KIND_VALUE      /* a value of the layout `name` says */
} AetherReplyKindClass;
typedef struct {
    AetherReplyKindClass cls;
    const char*          name;   /* interned; NULL but for the last two */
} AetherReplyKindOf;
AetherReplyKindOf aether_reply_kind(Type* t);

/* Is a reply of type `got` what an ask typed `want` reads? 2 when it is a
 * number the conversion can cut (a fraction, or 64 bits into 32), 0 when it
 * is another type altogether. */
int aether_reply_reads_as(Type* want, Type* got);

/* The value of `null`, `none` or `[]`. */
int aether_reply_is_zero(const ASTNode* value);

#endif /* AETHER_ACTOR_REPLY_H */
