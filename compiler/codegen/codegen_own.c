/* R2/R3 for every owning type, generated once per type (#2921).
 *
 * A value of an owning type holds counted parts: strings, closure
 * environments, and composites (structs, tuples, optionals, fixed-size
 * arrays, sums) of those. Every place that holds one does
 * the same things with it, through functions generated for its type:
 *
 *   _ae_retain_<M>(T* p)        take a reference to every part of *p in
 *                               place: a bit copy becomes a value of its own
 *   _ae_drop_<M>(T* p)          release every part of *p and empty it
 *   _ae_publish_<M>(T* p)       publish every string part, for a place
 *                               other threads read (#2919)
 *   _ae_drop_unwind_<M>(p)      the drop the unwind journal runs on a place
 *                               a panic leaves (#2923)
 *   _ae_keep_<M>(p)             copy every slice in *p that views storage of
 *                               the running frame, for a place that outlives
 *                               it (#4294); a slice type's takes the slice
 *                               and returns it
 *
 * A fixed-size array's take the address of its first element. A struct's
 * are its _aether_copy_<Name> / _aether_drop_<Name> (codegen_func.c), which this file
 * calls for a struct part. A sum's apply its variant struct's to the variant
 * the tag names (#3005): a sum owns what its variants own (R1). Every type
 * that reaches a place is registered by the walk over the program
 * (own_collect_types) and the functions are emitted once all types are
 * complete (emit_own_ops), prototypes first, so nested composites call each
 * other in any order. */

#include "codegen_internal.h"

typedef struct {
    Type* type;
    const char* mangled;
} OwnType;

/* #3568: a counted slice buffer whose elements own something (strings,
 * closures, structs or composites that hold them) carries its element
 * type's drop, copy and publish in its header, `_ae_sops_<M>`
 * (own_slice_ops), one static table per element type `<M>`, generated with
 * the element copy `_ae_scopy_<M>(p)` and publish `_ae_spub_<M>(p)`. A
 * slice of slices uses the runtime's own
 * (aether_slice_row_ops): each row carries its element type itself. */
static Type** g_sops_types = NULL;
static int g_sops_count = 0;
static int g_sops_cap = 0;

static OwnType* g_own_types = NULL;
static int g_own_count = 0;
static int g_own_cap = 0;
static int g_own_emitted = 0;

static int is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_';
}

static const char* sanitize(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i < n; i++) out[i] = is_ident_char(s[i]) ? s[i] : '_';
    const char* r = cg_intern_n(out, n);
    free(out);
    return r;
}

static const char* own_mangle(Type* t) {
    /* A slice part (#3568): its element type's, marked; no size. */
    if (type_is_slice(t)) return cg_internf("s_%s", own_mangle(t->element_type));
    if (t->kind == TYPE_ARRAY)
        return cg_internf("arr%d_%s", t->array_size, own_mangle(t->element_type));
    if (t->kind == TYPE_STRING) return "str";
    if (t->kind == TYPE_FUNCTION) return "fn";
    return sanitize(get_c_type(t));
}

/* A sum's variants (#3005), as its definition names them, wherever the Type
 * came from (one the type checker did not fill has no variant list):
 * own_sum_arity counts them, own_sum_variant gives the i-th one's name when
 * that variant struct owns, NULL when it does not. */
static ASTNode* own_sum_def(CodeGenerator* gen, Type* t) {
    if (!gen || !gen->program || !t || t->kind != TYPE_SUM || !t->struct_name) return NULL;
    return find_sum_definition_by_name(gen->program, t->struct_name);
}

static int own_sum_arity(CodeGenerator* gen, Type* t) {
    ASTNode* def = own_sum_def(gen, t);
    return def ? def->child_count : 0;
}

static const char* own_sum_variant(CodeGenerator* gen, Type* t, int i) {
    ASTNode* def = own_sum_def(gen, t);
    ASTNode* v = def && i < def->child_count ? def->children[i] : NULL;
    if (!v || v->type != AST_IDENTIFIER || !v->value) return NULL;
    ASTNode* sd = find_struct_definition_by_name(gen->program, v->value);
    return sd && struct_owns_heap_strings(gen, sd) ? v->value : NULL;
}

/* #3568: does a part of type `t` (a field, a tuple part, an optional's
 * value, an element of a fixed-size array, a closure's capture, a message
 * field, a state field) own something: an owning type, or a slice, which
 * holds a reference to the counted buffer it views. A slice local, a slice
 * parameter and a slice result are slice ownership's (slice_own.c), so
 * own_type_owns, which places of every kind ask, leaves the bare slice
 * out. */
int own_part_owns(CodeGenerator* gen, Type* t) {
    return type_is_slice(t) || own_type_owns(gen, t);
}

int own_type_owns(CodeGenerator* gen, Type* t) {
    if (!t) return 0;
    switch (t->kind) {
    case TYPE_STRING:
        return 1;
    case TYPE_FUNCTION:
        return !t->is_fnptr;
    case TYPE_STRUCT:
        return struct_owning_strings(gen, t) != NULL;
    case TYPE_TUPLE:
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            if (own_part_owns(gen, t->tuple_types[i])) return 1;
        return 0;
    case TYPE_OPTIONAL:
        return own_part_owns(gen, t->element_type);
    case TYPE_ARRAY:
        return t->array_size > 0 && own_part_owns(gen, t->element_type);
    case TYPE_PTR:
        return is_string_seq_ptr_type(t);
    case TYPE_SUM:
        for (int i = 0; i < own_sum_arity(gen, t); i++)
            if (own_sum_variant(gen, t, i)) return 1;
        return 0;
    default:
        return 0;
    }
}

/* A composite whose functions this file emits (a struct has its own). */
static int own_is_composite(Type* t) {
    return t->kind == TYPE_TUPLE || t->kind == TYPE_OPTIONAL || t->kind == TYPE_SUM ||
           (t->kind == TYPE_ARRAY && t->array_size > 0);
}

/* An owning composite C holds as a value (a tuple, an optional, a sum):
 * every place takes, copies and drops one by the functions this file
 * emits for its type, whichever of those kinds it is (#3005). */
int own_value_composite(CodeGenerator* gen, Type* t) {
    return t && (t->kind == TYPE_TUPLE || t->kind == TYPE_OPTIONAL || t->kind == TYPE_SUM) &&
           own_type_owns(gen, t);
}

static void own_register(CodeGenerator* gen, Type* t) {
    if (!t || !own_is_composite(t) || !own_type_owns(gen, t)) return;
    const char* m = own_mangle(t);
    for (int i = 0; i < g_own_count; i++)
        if (strcmp(g_own_types[i].mangled, m) == 0) return;
    if (g_own_emitted) {
        fprintf(stderr, "aetherc: internal error: the ownership functions of %s were "
                        "asked for after they were emitted\n", get_c_type(t));
        exit(1);
    }
    /* Parts first, so a part's functions are declared before its holder's
     * (the prototypes make the order free, the registry stays readable). */
    if (t->kind == TYPE_TUPLE) {
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            own_register(gen, t->tuple_types[i]);
    } else if (t->kind != TYPE_SUM) {   /* a sum's parts are structs */
        own_register(gen, t->element_type);
    }
    if (g_own_count == g_own_cap) {
        g_own_cap = g_own_cap ? g_own_cap * 2 : 16;
        g_own_types = (OwnType*)aether_xrealloc(g_own_types, (size_t)g_own_cap * sizeof(OwnType));
    }
    g_own_types[g_own_count].type = clone_type(t);
    g_own_types[g_own_count].mangled = m;
    g_own_count++;
}

static const char* own_slice_mangle(Type* t) {
    if (type_is_slice(t)) return cg_internf("s_%s", own_slice_mangle(t->element_type));
    return own_mangle(t);
}

/* ---- #4294: slices of a frame's storage, copied for a place that outlives it ---- */

static const char* own_ptr_type(Type* t);

/* The types whose _ae_keep_<M> is emitted: those a state field, a reply or a
 * message field holds, and their parts, that hold a slice. A slice whose
 * elements hold none needs no function (aether_slice_keep). */
static OwnType* g_keep_types = NULL;
static int g_keep_count = 0;
static int g_keep_cap = 0;

static ASTNode* own_keep_struct(CodeGenerator* gen, Type* t) {
    ASTNode* sd = gen && gen->program && t->struct_name
                      ? find_struct_definition_by_name(gen->program, t->struct_name) : NULL;
    /* C lays an `extern struct` out: its slice field is C's bare pointer. */
    return sd && sd->annotation && strncmp(sd->annotation, "extern", 6) == 0 ? NULL : sd;
}

/* Does a value of type `t` hold a slice in itself, not behind a pointer or
 * in a closure's environment? */
int own_holds_slice(CodeGenerator* gen, Type* t) {
    if (!t) return 0;
    if (type_is_slice(t)) return 1;
    switch (t->kind) {
    case TYPE_ARRAY:
    case TYPE_OPTIONAL:
        return own_holds_slice(gen, t->element_type);
    case TYPE_TUPLE:
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            if (own_holds_slice(gen, t->tuple_types[i])) return 1;
        return 0;
    case TYPE_STRUCT: {
        ASTNode* sd = own_keep_struct(gen, t);
        for (int i = 0; sd && i < sd->child_count; i++) {
            ASTNode* f = sd->children[i];
            if (f && f->type == AST_STRUCT_FIELD && own_holds_slice(gen, f->node_type)) return 1;
        }
        return 0;
    }
    case TYPE_SUM:
        for (int i = 0; i < own_sum_arity(gen, t); i++) {
            const char* v = own_sum_variant(gen, t, i);
            if (!v) continue;
            Type* vt = create_type(TYPE_STRUCT);
            vt->struct_name = strdup(v);
            int holds = own_holds_slice(gen, vt);
            free_type(vt);
            if (holds) return 1;
        }
        return 0;
    default:
        return 0;
    }
}

static int own_keep_is_leaf(CodeGenerator* gen, Type* t) {
    return type_is_slice(t) && !own_holds_slice(gen, t->element_type);
}

static void own_register_keep(CodeGenerator* gen, Type* t) {
    if (!own_holds_slice(gen, t) || own_keep_is_leaf(gen, t)) return;
    const char* m = own_mangle(t);
    for (int i = 0; i < g_keep_count; i++)
        if (strcmp(g_keep_types[i].mangled, m) == 0) return;
    if (g_keep_count == g_keep_cap) {
        g_keep_cap = g_keep_cap ? g_keep_cap * 2 : 8;
        g_keep_types = (OwnType*)aether_xrealloc(g_keep_types, (size_t)g_keep_cap * sizeof(OwnType));
    }
    g_keep_types[g_keep_count].type = clone_type(t);
    g_keep_types[g_keep_count].mangled = m;
    g_keep_count++;
    if (t->kind == TYPE_TUPLE) {
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            own_register_keep(gen, t->tuple_types[i]);
    } else if (t->kind == TYPE_STRUCT) {
        ASTNode* sd = own_keep_struct(gen, t);
        for (int i = 0; sd && i < sd->child_count; i++)
            if (sd->children[i] && sd->children[i]->type == AST_STRUCT_FIELD)
                own_register_keep(gen, sd->children[i]->node_type);
    } else if (t->kind == TYPE_SUM) {
        for (int i = 0; i < own_sum_arity(gen, t); i++) {
            const char* v = own_sum_variant(gen, t, i);
            if (!v) continue;
            Type* vt = create_type(TYPE_STRUCT);
            vt->struct_name = strdup(v);
            own_register_keep(gen, vt);
            free_type(vt);
        }
    } else {
        own_register_keep(gen, t->element_type);
    }
}

static const char* own_keep_fn(CodeGenerator* gen, Type* t) {
    const char* m = own_mangle(t);
    for (int i = 0; i < g_keep_count; i++)
        if (strcmp(g_keep_types[i].mangled, m) == 0) return cg_internf("_ae_keep_%s", m);
    fprintf(stderr, "aetherc: internal error: no function copies the slices of %s out of a frame\n",
            get_c_type(t));
    (void)gen;
    exit(1);
}

/* The C a slice value of type `t` is written after to be kept, and in
 * `*close` what follows it. `in`: the arrays whose views are copied, as C
 * (keep_spans), "NULL" for all the frame's. */
const char* own_kept_slice(CodeGenerator* gen, Type* t, const char* in, const char** close) {
    if (own_keep_is_leaf(gen, t)) {
        *close = cg_internf(", sizeof(%s), %s, %s)", get_c_type(t->element_type),
                            own_slice_ops(gen, t), in);
        return "aether_slice_keep(";
    }
    *close = cg_internf(", %s)", in);
    return cg_internf("%s(", own_keep_fn(gen, t));
}

/* The slices in the value of type `t` at lvalue `lv` that look into the
 * arrays `in` names, copied, as one C expression; NULL when it holds no
 * slice. */
const char* own_keep_call(CodeGenerator* gen, Type* t, const char* lv, const char* in) {
    if (!own_holds_slice(gen, t)) return NULL;
    if (type_is_slice(t)) {
        const char* close;
        const char* open = own_kept_slice(gen, t, in, &close);
        return cg_internf("%s = %s%s%s", lv, open, lv, close);
    }
    return cg_internf("%s(%s%s, %s)", own_keep_fn(gen, t), t->kind == TYPE_ARRAY ? "" : "&", lv, in);
}

static void own_emit_keep_part(CodeGenerator* gen, Type* t, const char* lv) {
    const char* call = own_keep_call(gen, t, lv, "in");
    if (call) fprintf(gen->output, "    %s;\n", call);
}

static void own_emit_keep_head(CodeGenerator* gen, OwnType* kt, const char* end) {
    if (type_is_slice(kt->type))
        fprintf(gen->output, "static AETHER_MAYBE_UNUSED AetherSlice _ae_keep_%s(AetherSlice s, AetherSpans* in)%s\n",
                kt->mangled, end);
    else
        fprintf(gen->output, "static AETHER_MAYBE_UNUSED void _ae_keep_%s(%s p, AetherSpans* in)%s\n",
                kt->mangled, own_ptr_type(kt->type), end);
}

static void emit_keep_fns(CodeGenerator* gen) {
    FILE* o = gen->output;
    if (g_keep_count == 0) return;
    fprintf(o, "\n/* #4294: slices of a frame's storage, copied for a place that outlives it. */\n");
    for (int i = 0; i < g_keep_count; i++) own_emit_keep_head(gen, &g_keep_types[i], ";");
    for (int i = 0; i < g_keep_count; i++) {
        Type* t = g_keep_types[i].type;
        own_emit_keep_head(gen, &g_keep_types[i], " {");
        switch (t->kind) {
        case TYPE_TUPLE:
            for (int j = 0; t->tuple_types && j < t->tuple_count; j++)
                own_emit_keep_part(gen, t->tuple_types[j], cg_internf("p->_%d", j));
            break;
        case TYPE_OPTIONAL:
            fprintf(o, "  if (p->has) {\n");
            own_emit_keep_part(gen, t->element_type, "p->val");
            fprintf(o, "  }\n");
            break;
        case TYPE_STRUCT: {
            ASTNode* sd = own_keep_struct(gen, t);
            for (int j = 0; sd && j < sd->child_count; j++) {
                ASTNode* f = sd->children[j];
                if (f && f->value && f->type == AST_STRUCT_FIELD)
                    own_emit_keep_part(gen, f->node_type, cg_internf("p->%s", f->value));
            }
            break;
        }
        case TYPE_SUM:
            fprintf(o, "  switch (p->tag) {\n");
            for (int j = 0; j < own_sum_arity(gen, t); j++) {
                const char* v = own_sum_variant(gen, t, j);
                if (!v) continue;
                Type* vt = create_type(TYPE_STRUCT);
                vt->struct_name = strdup(v);
                fprintf(o, "  case %s__%s: {\n", t->struct_name, v);
                own_emit_keep_part(gen, vt, cg_internf("p->data.%s_", v));
                fprintf(o, "    break;\n  }\n");
                free_type(vt);
            }
            fprintf(o, "  default: break;\n  }\n");
            break;
        default:
            if (!type_is_slice(t)) {
                fprintf(o, "  for (int _i = 0; _i < %d; _i++) {\n", t->array_size);
                own_emit_keep_part(gen, t->element_type, "p[_i]");
                fprintf(o, "  }\n");
                break;
            }
            const char* ect = get_c_type(t->element_type);
            fprintf(o, "    uint64_t _i = 0, _n = 0;\n");
            fprintf(o, "    s = aether_slice_keep(s, sizeof(%s), %s, in);\n", ect,
                    own_slice_ops(gen, t));
            fprintf(o, "    %s* e = (%s*)aether_slice_keep_rows(s, &_i, &_n);\n", ect, ect);
            fprintf(o, "    uint64_t _f = _i; int _l = in ? in->left : 0;\n");
            fprintf(o, "  if (e) for (; _i < _n; _i++) {\n");
            own_emit_keep_part(gen, t->element_type, "e[_i]");
            fprintf(o, "  }\n    if (e && in && in->left != _l) aether_slice_keep_again(s, _f);\n"
                       "    return s;\n");
            break;
        }
        fprintf(o, "}\n");
    }
}

static void own_register_sops(CodeGenerator* gen, Type* et);
static void emit_slice_ops(CodeGenerator* gen);

static void own_collect_type(CodeGenerator* gen, Type* t, int depth) {
    if (!t || depth > 16) return;
    own_register(gen, t);
    if (type_is_slice(t) && t->element_type) own_register_sops(gen, t->element_type);
    if (t->kind == TYPE_TUPLE) {
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            own_collect_type(gen, t->tuple_types[i], depth + 1);
    } else if (t->kind == TYPE_FUNCTION) {
        for (int i = 0; t->param_types && i < t->param_count; i++)
            own_collect_type(gen, t->param_types[i], depth + 1);
        own_collect_type(gen, t->return_type, depth + 1);
    } else {
        own_collect_type(gen, t->element_type, depth + 1);
    }
}

/* #4294: the types of the places whose slices are copied out of a frame: a
 * state field, a message field, a reply, a module-level `var`, and what a
 * handler stores into, which may lie behind a pointer the state holds. */
static int g_keep_in_actor = 0;

/* Does an arm copy what it gives out of its own arrays (`arm_keep`)? */
static int g_arm_keeps = 0;

static void own_collect_keeps(CodeGenerator* gen, ASTNode* node) {
    ASTNode* first = node->child_count > 0 ? node->children[0] : NULL;
    /* #4300: a place given a view of an array of a block inside its own. */
    if (annotation_has_marker(node->annotation, "arm_keep")) {
        g_arm_keeps = 1;
        own_register_keep(gen, node->node_type);
    }
    if (annotation_has_marker(node->annotation, "frame_keep")) {
        own_register_keep(gen, node->node_type);
        if (node->type == AST_FUNCTION_CALL && first && type_is_slice(first->node_type)) {
            own_register_keep(gen, first->node_type);
            own_register_keep(gen, first->node_type->element_type);
        }
        if (node->type == AST_TUPLE_DESTRUCTURE)
            for (int i = 0; i + 1 < node->child_count; i++)
                if (node->children[i]) own_register_keep(gen, node->children[i]->node_type);
    }
    switch (node->type) {
    case AST_STATE_DECLARATION:
    case AST_MESSAGE_FIELD:
        own_register_keep(gen, node->node_type);
        return;
    case AST_CONST_DECLARATION:
        if (node->annotation && strcmp(node->annotation, "global_var") == 0)
            own_register_keep(gen, node->node_type ? node->node_type : first ? first->node_type : NULL);
        return;
    case AST_REPLY_STATEMENT:
    case AST_ASSIGNMENT:
    case AST_BINARY_EXPRESSION:
        if (first && (g_keep_in_actor || node->type == AST_REPLY_STATEMENT) &&
            (node->type != AST_BINARY_EXPRESSION || (node->value && strcmp(node->value, "=") == 0)))
            own_register_keep(gen, first->node_type);
        return;
    case AST_FUNCTION_CALL:
        if (first && g_keep_in_actor && node->value && strncmp(node->value, "__slice_", 8) == 0) {
            own_register_keep(gen, node->node_type);
            own_register_keep(gen, first->node_type);
            if (type_is_slice(first->node_type)) own_register_keep(gen, first->node_type->element_type);
        }
        return;
    default:
        return;
    }
}

/* An arm's value is copied as the place takes it: an optional or a sum the
 * place wraps it in (`let z: int[]? = match ..`) is copied whole, and which
 * place that is the arm does not say, so each such type of the program has
 * its function (static, unused where none is written). */
void own_collect_arm_keeps(CodeGenerator* gen) {
    if (!g_arm_keeps) return;
    g_arm_keeps = 0;
    for (int i = 0; i < g_own_count; i++) own_register_keep(gen, g_own_types[i].type);
}

void own_collect_types(CodeGenerator* gen, ASTNode* node) {
    if (!node) return;
    own_collect_type(gen, node->node_type, 0);
    own_collect_keeps(gen, node);
    int in_actor = g_keep_in_actor;
    if (node->type == AST_ACTOR_DEFINITION) g_keep_in_actor = 1;
    for (int i = 0; i < node->child_count; i++) own_collect_types(gen, node->children[i]);
    g_keep_in_actor = in_actor;
}

static OwnType* own_find(CodeGenerator* gen, Type* t) {
    const char* m = own_mangle(t);
    for (int i = 0; i < g_own_count; i++)
        if (strcmp(g_own_types[i].mangled, m) == 0) return &g_own_types[i];
    fprintf(stderr, "aetherc: internal error: no ownership functions for %s\n", get_c_type(t));
    (void)gen;
    exit(1);
}

/* The C parameter type the functions of `t` take: a pointer to the value,
 * or to the first element of an array. */
static const char* own_ptr_type(Type* t) {
    if (t->kind == TYPE_ARRAY) return cg_internf("%s*", get_c_type(t->element_type));
    return cg_internf("%s*", get_c_type(t));
}

/* OWN_PUBLISH of the part of type `pt` at lvalue `lv` as one call, for an
 * expression as well as a statement, or NULL when it has nothing to publish
 * (a closure's environment is counted atomically already; a string
 * sequence's cells are not published, as own_emit_part does not). */
const char* own_publish_call(CodeGenerator* gen, Type* pt, const char* lv) {
    if (type_is_slice(pt)) return cg_internf("aether_slice_publish(%s)", lv);   /* #3568 */
    if (!own_type_owns(gen, pt)) return NULL;
    switch (pt->kind) {
    case TYPE_STRING:
        return cg_internf("aether_string_publish(%s)", lv);
    case TYPE_FUNCTION:
    case TYPE_PTR:
        return NULL;
    case TYPE_STRUCT:
        return cg_internf("%s_publish(&%s)", struct_owning_strings(gen, pt), lv);
    default:
        return cg_internf("_ae_publish_%s(%s%s)", own_find(gen, pt)->mangled,
                          pt->kind == TYPE_ARRAY ? "" : "&", lv);
    }
}

/* One statement on the part of type `pt` at lvalue `lv`: OWN_RETAIN takes a
 * reference to it, OWN_DROP releases it and empties the part, OWN_ZERO
 * empties it without a release (what a move leaves behind), OWN_PUBLISH
 * makes its strings' counts atomic, for a place other threads read
 * (#2919; a closure environment's count is atomic already). */
void own_emit_part(CodeGenerator* gen, Type* pt, const char* lv, OwnOp op) {
    FILE* o = gen->output;
    if (!own_part_owns(gen, pt)) return;
    /* #3568: a slice part holds a reference to the counted buffer it views
     * (none for an uncounted one, which these leave alone). */
    if (type_is_slice(pt)) {
        if (op == OWN_RETAIN) fprintf(o, "    aether_slice_retain(%s);\n", lv);
        else if (op == OWN_DROP) fprintf(o, "    aether_slice_release((AetherSlice*)&(%s));\n", lv);
        else if (op == OWN_PUBLISH) fprintf(o, "    aether_slice_publish(%s);\n", lv);
        else fprintf(o, "    (void)aether_slice_take((AetherSlice*)&(%s));\n", lv);
        return;
    }
    switch (pt->kind) {
    case TYPE_STRING:
        if (op == OWN_RETAIN) fprintf(o, "    %s = aether_uniform_heap_str(%s, 0);\n", lv, lv);
        else if (op == OWN_DROP) fprintf(o, "    aether_heap_str_free(%s); %s = (const char*)0;\n", lv, lv);
        else if (op == OWN_PUBLISH) fprintf(o, "    aether_string_publish(%s);\n", lv);
        else fprintf(o, "    %s = (const char*)0;\n", lv);
        return;
    case TYPE_FUNCTION:
        if (op == OWN_PUBLISH) return;
        if (op == OWN_RETAIN) fprintf(o, "    _aether_closure_env_retain(%s.env);\n", lv);
        else if (op == OWN_DROP)
            fprintf(o, "    _aether_closure_env_release(%s.env); %s.env = (void*)0;\n", lv, lv);
        else fprintf(o, "    %s.env = (void*)0;\n", lv);
        return;
    case TYPE_PTR:   /* a string sequence: its cells are counted */
        if (op == OWN_RETAIN) fprintf(o, "    %s = string_seq_retain(%s);\n", lv, lv);
        else if (op == OWN_DROP) fprintf(o, "    string_seq_free(%s); %s = (StringSeq*)0;\n", lv, lv);
        else if (op == OWN_ZERO) fprintf(o, "    %s = (StringSeq*)0;\n", lv);
        return;
    case TYPE_STRUCT: {
        const char* s = struct_owning_strings(gen, pt);
        if (op == OWN_RETAIN) fprintf(o, "    %s = _aether_copy_%s(%s);\n", lv, s, lv);
        else if (op == OWN_DROP) fprintf(o, "    _aether_drop_%s(&%s);\n", s, lv);
        else if (op == OWN_PUBLISH) fprintf(o, "    %s_publish(&%s);\n", s, lv);
        else fprintf(o, "    (void)_aether_move_%s(&%s);\n", s, lv);
        return;
    }
    default: {
        if (op == OWN_ZERO) {
            /* (void*): cl.exe reads the `const` of a `const char*` array's
             * elements as the array's (C4090, #2799). */
            fprintf(o, "    memset((void*)&%s, 0, sizeof(%s));\n", lv, lv);
            return;
        }
        OwnType* ot = own_find(gen, pt);
        fprintf(o, "    _ae_%s_%s(%s%s);\n",
                op == OWN_RETAIN ? "retain" : op == OWN_DROP ? "drop" : "publish", ot->mangled,
                pt->kind == TYPE_ARRAY ? "" : "&", lv);
        return;
    }
    }
}

/* The prototypes of the functions of composite type `t`, for a struct's
 * functions that call them ahead of the definitions (emit_own_ops). */
void own_emit_prototypes(CodeGenerator* gen, Type* t) {
    if (!t || !own_is_composite(t) || !own_type_owns(gen, t)) return;
    OwnType* ot = own_find(gen, t);
    const char* pt = own_ptr_type(ot->type);
    fprintf(gen->output, "static inline AETHER_MAYBE_UNUSED void _ae_retain_%s(%s p);\n",
            ot->mangled, pt);
    fprintf(gen->output, "static inline AETHER_MAYBE_UNUSED void _ae_drop_%s(%s p);\n",
            ot->mangled, pt);
    fprintf(gen->output, "static inline AETHER_MAYBE_UNUSED void _ae_publish_%s(%s p);\n",
            ot->mangled, pt);
}

static void own_emit_body(CodeGenerator* gen, Type* t, OwnOp op) {
    FILE* o = gen->output;
    switch (t->kind) {
    case TYPE_TUPLE:
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            own_emit_part(gen, t->tuple_types[i], cg_internf("p->_%d", i), op);
        return;
    case TYPE_OPTIONAL:
        fprintf(o, "  if (p->has) {\n");
        own_emit_part(gen, t->element_type, "p->val", op);
        if (op == OWN_DROP) fprintf(o, "    p->has = 0;\n");
        fprintf(o, "  }\n");
        return;
    case TYPE_ARRAY:
        fprintf(o, "  for (int _i = 0; _i < %d; _i++) {\n", t->array_size);
        own_emit_part(gen, t->element_type, "p[_i]", op);
        fprintf(o, "  }\n");
        return;
    case TYPE_SUM:
        /* The variant the tag names, by its struct's functions (#3005). */
        fprintf(o, "  switch (p->tag) {\n");
        for (int i = 0; i < own_sum_arity(gen, t); i++) {
            const char* v = own_sum_variant(gen, t, i);
            if (!v) continue;
            Type* vt = create_type(TYPE_STRUCT);
            vt->struct_name = strdup(v);
            fprintf(o, "  case %s__%s: {\n", t->struct_name, v);
            own_emit_part(gen, vt, cg_internf("p->data.%s_", v), op);
            fprintf(o, "    break;\n  }\n");
            free_type(vt);
        }
        fprintf(o, "  default: break;\n  }\n");
        return;
    default:
        return;
    }
}

void emit_own_ops(CodeGenerator* gen) {
    if (g_own_count == 0) {
        emit_slice_ops(gen);
        emit_keep_fns(gen);
        g_own_emitted = 1;
        return;
    }
    FILE* o = gen->output;
    /* A tuple or optional reached only inside a body would get its typedef
     * there, out of the scope these functions are written in. */
    for (int i = 0; i < g_own_count; i++) {
        if (g_own_types[i].type->kind == TYPE_TUPLE) ensure_tuple_typedef(gen, g_own_types[i].type);
        else if (g_own_types[i].type->kind == TYPE_OPTIONAL)
            ensure_optional_typedef(gen, g_own_types[i].type);
    }
    fprintf(o, "\n/* Ownership of composite values (#2921): retain and drop every part. */\n");
    for (int i = 0; i < g_own_count; i++) {
        OwnType* ot = &g_own_types[i];
        const char* pt = own_ptr_type(ot->type);
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_retain_%s(%s p);\n", ot->mangled, pt);
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_drop_%s(%s p);\n", ot->mangled, pt);
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_publish_%s(%s p);\n", ot->mangled, pt);
    }
    for (int i = 0; i < g_own_count; i++) {
        OwnType* ot = &g_own_types[i];
        const char* pt = own_ptr_type(ot->type);
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_retain_%s(%s p) {\n", ot->mangled, pt);
        own_emit_body(gen, ot->type, OWN_RETAIN);
        fprintf(o, "}\n");
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_drop_%s(%s p) {\n", ot->mangled, pt);
        own_emit_body(gen, ot->type, OWN_DROP);
        fprintf(o, "}\n");
        fprintf(o, "static inline AETHER_MAYBE_UNUSED void _ae_publish_%s(%s p) {\n", ot->mangled, pt);
        own_emit_body(gen, ot->type, OWN_PUBLISH);
        fprintf(o, "}\n");
        fprintf(o, "static AETHER_MAYBE_UNUSED void _ae_drop_unwind_%s(const void* p) {\n", ot->mangled);
        fprintf(o, "    _ae_drop_%s((%s)(void*)p);\n", ot->mangled, pt);
        fprintf(o, "}\n");
        /* A shared cell holding one (a variable a closure writes): the last
         * holder drops what it holds, then frees the cell (#2458). */
        fprintf(o, "static AETHER_MAYBE_UNUSED void _ae_cell_release_%s(const void* cell) {\n", ot->mangled);
        fprintf(o, "    if (!cell) return;\n");
        fprintf(o, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;\n");
        fprintf(o, "    if (_aether_cell_last(h)) { _ae_drop_%s((%s)(void*)cell); free(h); }\n", ot->mangled, pt);
        fprintf(o, "}\n");
    }
    emit_slice_ops(gen);
    emit_keep_fns(gen);
    g_own_emitted = 1;
}

/* The cell release of the composite whose C type is spelled `c_type` (a
 * cell's type is known by its spelling, promoted_cell_release_fn), or NULL
 * when no owning composite has it. */
const char* own_cell_release_fn(const char* c_type) {
    for (int i = 0; c_type && i < g_own_count; i++)
        if (strcmp(get_c_type(g_own_types[i].type), c_type) == 0)
            return cg_internf("_ae_cell_release_%s", g_own_types[i].mangled);
    return NULL;
}

/* The local `name` of owning type `t` as an lvalue own_emit_part takes: a
 * volatile local (one a `try` body writes, #2690) seen through a plain
 * pointer, as the generated functions take it. */
const char* own_place_lvalue(Type* t, const char* name) {
    if (type_is_sized_array(t)) return cg_internf("((%s*)%s)", get_c_type(t->element_type), name);
    return cg_internf("(*(%s*)&%s)", get_c_type(t), name);
}

/* The drop the unwind journal runs on a place of owning type `t` (#2923). */
const char* own_unwind_fn(CodeGenerator* gen, Type* t) {
    if (type_is_slice(t)) return "aether_slice_release_at";   /* #3568 */
    if (t->kind == TYPE_STRING) return "_aether_string_drop_unwind";
    if (t->kind == TYPE_FUNCTION) return "_aether_closure_drop_unwind";
    if (t->kind == TYPE_PTR) return "_aether_seq_drop_unwind";
    const char* s = struct_owning_strings(gen, t);
    if (s) return cg_internf("_aether_udrop_%s", s);
    return own_fn(gen, t, "drop_unwind");
}

/* The value `lv` of owning type `t` (a slice too), which a place holds, made
 * a reference of its own in place: one C expression, where own_emit_part
 * writes statements. */
const char* own_retain_expr(CodeGenerator* gen, Type* t, const char* lv) {
    if (type_is_slice(t)) return cg_internf("aether_slice_retain(%s)", lv);
    if (t->kind == TYPE_STRING) return cg_internf("(void)(%s = aether_uniform_heap_str(%s, 0))", lv, lv);
    if (t->kind == TYPE_FUNCTION) return cg_internf("_aether_closure_env_retain(%s.env)", lv);
    if (t->kind == TYPE_PTR) return cg_internf("(void)(%s = string_seq_retain(%s))", lv, lv);
    const char* s = struct_owning_strings(gen, t);
    if (s) return cg_internf("(void)(%s = _aether_copy_%s(%s))", lv, s, lv);
    return cg_internf("%s(%s%s)", own_fn(gen, t, "retain"), type_is_sized_array(t) ? "" : "&", lv);
}

/* The value `lv` of owning type `t` (a slice too) given back, one C
 * expression. */
const char* own_drop_expr(CodeGenerator* gen, Type* t, const char* lv) {
    return cg_internf("%s((void*)%s%s)", own_unwind_fn(gen, t), type_is_sized_array(t) ? "" : "&", lv);
}

const char* own_fn(CodeGenerator* gen, Type* t, const char* op) {
    return cg_internf("_ae_%s_%s", op, own_find(gen, t)->mangled);
}

/* Does a counted buffer of elements of type `et` need its element type's
 * drop and copy: an element that owns something of its own (a string, a
 * closure, a struct or composite that holds one)? A slice of slices has
 * the runtime's row ops; a slice of fixed-size arrays is not grown. */
static int own_sops_needed(CodeGenerator* gen, Type* et) {
    return et && !type_is_slice(et) && et->kind != TYPE_ARRAY && own_type_owns(gen, et);
}

static void own_register_sops(CodeGenerator* gen, Type* et) {
    if (!own_sops_needed(gen, et)) return;
    const char* m = own_slice_mangle(et);
    for (int i = 0; i < g_sops_count; i++)
        if (strcmp(own_slice_mangle(g_sops_types[i]), m) == 0) return;
    if (g_own_emitted) {
        fprintf(stderr, "aetherc: internal error: the element ops of %s[] were asked for "
                        "after they were emitted\n", get_c_type(et));
        exit(1);
    }
    if (g_sops_count == g_sops_cap) {
        g_sops_cap = g_sops_cap ? g_sops_cap * 2 : 8;
        g_sops_types = (Type**)aether_xrealloc(g_sops_types, (size_t)g_sops_cap * sizeof(Type*));
    }
    g_sops_types[g_sops_count++] = clone_type(et);
}

/* #3568: the element ops a counted buffer of slice type `t` carries in its
 * header (aether_slice_alloc, aether_slice_grow1), as C: NULL when its
 * elements own nothing. */
const char* own_slice_ops(CodeGenerator* gen, Type* t) {
    Type* et = t && type_is_slice(t) ? t->element_type : NULL;
    if (!et) return "NULL";
    if (type_is_slice(et)) return "aether_slice_row_ops()";
    if (!own_sops_needed(gen, et)) return "NULL";
    own_register_sops(gen, et);
    return cg_internf("&_ae_sops_%s", own_slice_mangle(et));
}

/* The element ops own_slice_ops names: the copy of one element in place,
 * and the table with the element type's unwind drop. */
static void emit_slice_ops(CodeGenerator* gen) {
    FILE* o = gen->output;
    if (g_sops_count == 0) return;
    fprintf(o, "\n/* Counted slice buffers (#3568): each element type's drop and copy. */\n");
    for (int i = 0; i < g_sops_count; i++) {
        Type* et = g_sops_types[i];
        const char* m = own_slice_mangle(et);
        fprintf(o, "static AETHER_MAYBE_UNUSED void _ae_scopy_%s(void* p) {\n", m);
        own_emit_part(gen, et, cg_internf("(*(%s*)p)", get_c_type(et)), OWN_RETAIN);
        fprintf(o, "}\n");
        /* #3568: what the element holds, made atomic with the buffer when
         * the buffer is published (aether_slice_publish). */
        fprintf(o, "static AETHER_MAYBE_UNUSED void _ae_spub_%s(void* p) {\n", m);
        fprintf(o, "    (void)p;\n");
        own_emit_part(gen, et, cg_internf("(*(%s*)p)", get_c_type(et)), OWN_PUBLISH);
        fprintf(o, "}\n");
        fprintf(o, "static AETHER_MAYBE_UNUSED const AetherSliceOps _ae_sops_%s = "
                   "{%s, _ae_scopy_%s, _ae_spub_%s};\n",
                m, own_unwind_fn(gen, et), m, m);
    }
}

void own_reset(void) {
    for (int i = 0; i < g_sops_count; i++) free_type(g_sops_types[i]);
    free(g_sops_types);
    g_sops_types = NULL;
    g_sops_count = g_sops_cap = 0;
    for (int i = 0; i < g_own_count; i++) free_type(g_own_types[i].type);
    for (int i = 0; i < g_keep_count; i++) free_type(g_keep_types[i].type);
    free(g_keep_types);
    g_keep_types = NULL;
    g_keep_count = g_keep_cap = 0;
    free(g_own_types);
    g_own_types = NULL;
    g_own_count = g_own_cap = 0;
    g_own_emitted = 0;
}
