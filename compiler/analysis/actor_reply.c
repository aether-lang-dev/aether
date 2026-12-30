#include "actor_reply.h"
#include "actor_protocol.h"

#include <string.h>

static ASTNode* unwrap_export(ASTNode* def) {
    return def && def->type == AST_EXPORT_STATEMENT && def->child_count > 0 ? def->children[0] : def;
}

static ASTNode* find_message_def(ASTNode* program, const char* name) {
    if (!program || !name) return NULL;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = unwrap_export(program->children[i]);
        if (c && c->type == AST_MESSAGE_DEFINITION && c->value &&
            strcmp(c->value, name) == 0) {
            return c;
        }
    }
    return NULL;
}

/* The field an asker reads out of a reply message: the first declared one.
 * `_message_id` is added by codegen, not by the user, so it never appears
 * in the definition being walked here. */
static ASTNode* first_message_field(ASTNode* msg_def) {
    if (!msg_def) return NULL;
    for (int i = 0; i < msg_def->child_count; i++) {
        ASTNode* f = msg_def->children[i];
        if (f && f->type == AST_MESSAGE_FIELD && f->value) return f;
    }
    return NULL;
}

int aether_reply_is_zero(const ASTNode* v) {
    if (!v) return 0;
    if (v->type == AST_NULL_LITERAL || v->type == AST_NONE_LITERAL) return 1;
    if (v->type == AST_SLICE_FROM_ARRAY && v->child_count > 0) return aether_reply_is_zero(v->children[0]);
    return v->type == AST_ARRAY_LITERAL && v->child_count == 0;
}

/* Searched through branches, so a reply inside an if or a match counts
 * (#736), but not through a nested function, actor or closure: their replies
 * belong to a different handler. */
void aether_each_reply(ASTNode* program, ASTNode* actor, ASTNode* node,
                       void (*fn)(const AetherReply* reply, void* ctx), void* ctx) {
    if (!node) return;
    if (node->type == AST_REPLY_STATEMENT) {
        ASTNode* payload = node->child_count > 0 ? node->children[0] : NULL;
        if (!payload) return;
        AetherReply r = { node, actor, NULL, NULL, 0 };
        if (payload->type == AST_MESSAGE_CONSTRUCTOR && payload->value) {
            ASTNode* field = first_message_field(find_message_def(program, payload->value));
            if (field) {
                r.type = field->node_type;
                r.field = field->value;
            }
        } else {
            r.type = payload->node_type;
            r.is_zero = aether_reply_is_zero(payload);
        }
        if (r.type && r.type->kind == TYPE_UNKNOWN) r.type = NULL;
        fn(&r, ctx);
        return;
    }
    if (node->type == AST_FUNCTION_DEFINITION ||
        node->type == AST_ACTOR_DEFINITION ||
        node->type == AST_BUILDER_FUNCTION ||
        node->type == AST_CLOSURE || node->type == AST_QUOTE) {
        return;
    }
    for (int i = 0; i < node->child_count; i++)
        aether_each_reply(program, actor, node->children[i], fn, ctx);
}

/* The body of the arm that takes `request`: the one that names it, or, with
 * `any`, a `_` arm, which takes every message no arm names (#3289). */
static ASTNode* arm_body_for(ASTNode* actor, const char* request, int any) {
    ASTNode* wildcard = NULL;
    for (int j = 0; j < actor->child_count; j++) {
        ASTNode* recv = actor->children[j];
        if (!recv || recv->type != AST_RECEIVE_STATEMENT) continue;
        for (int k = 0; k < recv->child_count; k++) {
            ASTNode* arm = recv->children[k];
            if (!arm || arm->type != AST_RECEIVE_ARM || arm->child_count < 2 || !arm->children[0]) continue;
            ASTNode* pattern = arm->children[0];
            if (pattern->type == AST_WILDCARD_PATTERN) wildcard = arm->children[1];
            else if (pattern->value && strcmp(pattern->value, request) == 0) return arm->children[1];
        }
    }
    return any ? wildcard : NULL;
}

/* A type with a part nothing has said yet: `none`'s, `[]`'s. */
static int type_is_open(Type* t) {
    if (!t || t->kind == TYPE_UNKNOWN) return 1;
    if (t->kind == TYPE_OPTIONAL || t->kind == TYPE_ARRAY) return type_is_open(t->element_type);
    return 0;
}

typedef struct {
    AetherReply first;   /* the reply the ask takes its type from */
    AetherReply other;   /* the first one not read as that */
} Replies;

static void take_reply(const AetherReply* r, void* ctx) {
    Replies* s = (Replies*)ctx;
    /* `none` and `[]` leave the type to the next reply, if it says more. So
     * does `null`, a bare pointer, to one of a type it is the zero of: read
     * as the pointer, a string replied beside it was no one's to release. */
    if (!s->first.stmt ||
        (s->first.is_zero && r->type &&
         (type_is_open(s->first.type) ||
          (s->first.type->kind == TYPE_PTR && ast_type_takes_null(r->type))))) {
        s->first = *r;
        return;
    }
    if (!s->other.stmt && !r->is_zero && s->first.type && r->type &&
        aether_reply_reads_as(s->first.type, r->type) != 1)
        s->other = *r;
}

static void replies_of(ASTNode* program, AetherAsked asked, const char* request, Replies* s) {
    memset(s, 0, sizeof *s);
    if (asked.actor) {
        ASTNode* body = arm_body_for(asked.actor, request, 1);
        aether_each_reply(program, asked.actor, body, take_reply, s);
        return;
    }
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* actor = unwrap_export(program->children[i]);
        if (!actor || actor->type != AST_ACTOR_DEFINITION) continue;
        if (asked.protocol) {
            const char* p = aether_actor_protocol_name(actor);
            if (!p || strcmp(p, asked.protocol) != 0) continue;
        }
        aether_each_reply(program, actor, arm_body_for(actor, request, 0), take_reply, s);
    }
}

Type* aether_reply_type(ASTNode* program, AetherAsked asked, const char* request,
                        AetherReply* first, AetherReply* other) {
    Replies s;
    memset(&s, 0, sizeof s);
    if (program && request) {
        replies_of(program, asked, request, &s);
        /* No reply there: any actor's says what the ask's value is, which is
         * then that type's zero. */
        if (!s.first.stmt && (asked.actor || asked.protocol)) {
            AetherAsked anyone = { NULL, NULL };
            replies_of(program, anyone, request, &s);
            memset(&s.other, 0, sizeof s.other);
        }
    }
    if (first) *first = s.first;
    if (other) *other = s.other;
    return s.first.type;
}

/* The bytes of a number, 0 for another type, and whether it is a float. */
static int number_size(Type* t, int* is_float) {
    *is_float = 0;
    switch (t->kind) {
        case TYPE_FLOAT: *is_float = 1; return 8;
        case TYPE_FLOAT32: *is_float = 1; return 4;
        case TYPE_LONGDOUBLE: *is_float = 1; return 16;
        case TYPE_INT64: case TYPE_UINT64: case TYPE_DURATION: case TYPE_BITSET: return 8;
        case TYPE_INT: case TYPE_UINT32: case TYPE_BOOL: case TYPE_ENUM: return 4;
        case TYPE_UINT16: return 2;
        case TYPE_UINT8: case TYPE_BYTE: return 1;
        case TYPE_BITSTRUCT: return t->element_type ? number_size(t->element_type, is_float) : 1;
        case TYPE_ISOLATED: return t->element_type ? number_size(t->element_type, is_float) : 0;
        default: return 0;
    }
}

/* The layout of a value by name, or NULL when a part of it is not known. The
 * numbers in it are told by size, and every pointer in it is one: `(null,
 * "missing")` beside `(row, "")` is one layout. */
static const char* layout_name(Type* t) {
    if (!t) return NULL;
    int is_float;
    int size = number_size(t, &is_float);
    if (size) return aether_internf("%c%d", is_float ? 'f' : 'i', size);
    switch (t->kind) {
        case TYPE_STRING: case TYPE_PTR: case TYPE_ACTOR_REF: return "p";
        case TYPE_FUNCTION: return t->is_fnptr ? "p" : "fn";
        case TYPE_STRUCT: case TYPE_SUM: case TYPE_MESSAGE:
            return t->struct_name ? aether_internf("<%s>", t->struct_name) : NULL;
        case TYPE_ISOLATED: return layout_name(t->element_type);
        case TYPE_OPTIONAL: {
            const char* e = layout_name(t->element_type);
            return e ? aether_internf("%s?", e) : NULL;
        }
        case TYPE_ARRAY: {
            const char* e = layout_name(t->element_type);
            if (!e) return NULL;
            return t->array_size > 0 ? aether_internf("%s[%d]", e, t->array_size)
                                     : aether_internf("%s[]", e);
        }
        case TYPE_TUPLE: {
            const char* all = "(";
            for (int i = 0; i < t->tuple_count; i++) {
                const char* e = layout_name(t->tuple_types[i]);
                if (!e) return NULL;
                all = aether_internf("%s%s,", all, e);
            }
            return all;
        }
        case TYPE_F32X4: case TYPE_F64X2: case TYPE_I32X4: case TYPE_I64X2: case TYPE_I16X8:
        case TYPE_F32X8: case TYPE_I32X8: case TYPE_F64X4: case TYPE_I64X4:
            return aether_internf("v%d", (int)t->kind);
        default: return NULL;
    }
}

AetherReplyKindOf aether_reply_kind(Type* t) {
    AetherReplyKindOf k = { REPLY_KIND_ANY, NULL };
    while (t && t->kind == TYPE_ISOLATED && t->element_type) t = t->element_type;
    if (!t) return k;
    int is_float;
    if (number_size(t, &is_float)) {
        k.cls = REPLY_KIND_NUMBER;
        return k;
    }
    switch (t->kind) {
        case TYPE_STRING: k.name = "string"; break;
        case TYPE_ACTOR_REF: k.name = "actor"; break;
        case TYPE_PTR: {
            const char* e = t->element_type ? layout_name(t->element_type) : NULL;
            if (e) k.name = aether_internf("*%s", e);
            else k.cls = REPLY_KIND_PTR;
            break;
        }
        case TYPE_FUNCTION:
            if (t->is_fnptr) { k.cls = REPLY_KIND_PTR; break; }
            /* fall through */
        default:
            k.name = layout_name(t);
            if (k.name) k.cls = REPLY_KIND_VALUE;
            return k;
    }
    if (k.name) k.cls = REPLY_KIND_POINTER;
    return k;
}

int aether_reply_reads_as(Type* want, Type* got) {
    AetherReplyKindOf w = aether_reply_kind(want), g = aether_reply_kind(got);
    if (w.cls == REPLY_KIND_ANY || g.cls == REPLY_KIND_ANY) return 1;
    if (w.cls == REPLY_KIND_NUMBER && g.cls == REPLY_KIND_NUMBER) {
        int wf, gf;
        int ws = number_size(want, &wf), gs = number_size(got, &gf);
        if (wf) return 1;
        return gf || (gs == 8 && ws < 8) ? 2 : 1;
    }
    int w_pointer = w.cls == REPLY_KIND_PTR || w.cls == REPLY_KIND_POINTER;
    int g_pointer = g.cls == REPLY_KIND_PTR || g.cls == REPLY_KIND_POINTER;
    if (w_pointer && g_pointer && (w.cls == REPLY_KIND_PTR || g.cls == REPLY_KIND_PTR)) return 1;
    return w.cls == g.cls && w.name && strcmp(w.name, g.name) == 0;
}
