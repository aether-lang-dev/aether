#include "../analysis/quote.h"
#include "../analysis/type_layout.h"
#include "../analysis/actor_protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdbool.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include "codegen_internal.h"
#include "../analysis/return_from.h"
#include "../../std/string/aether_string_abi.h"
#include "aether_stdlib_symbols.h"   /* #1366: generated */
#include "../aether_module.h"
#include "../aether_error.h"
#include "../analysis/contract_eval.h"
#include "../aether_lib_strings.h"   /* #3481: what a library value holds, read as `ae` reads it */
#include "../analysis/actor_reply.h"
#include "../analysis/sandbox_trust.h"
#include "../analysis/hoist.h"
#include "optimizer.h"   /* optimize_constant_folding: a catalog constant's value */
#include "../../runtime/aether_abi.h"   /* #2957: the runtime ABI the C it writes is for */
#include "../../include/libaether.h"   /* #2957: AETHER_HOST_ABI */

/* The AetherString header the emitted C inspects, from the definition the
 * runtime uses (std/string/aether_string_abi.h): its magic's bytes in
 * memory order, and its field list as text. */
#define AE_STR_MAGIC_B0 ((unsigned)(AETHER_STRING_MAGIC & 0xFFu))
#define AE_STR_MAGIC_B1 ((unsigned)((AETHER_STRING_MAGIC >> 8) & 0xFFu))
#define AE_STR_MAGIC_B2 ((unsigned)((AETHER_STRING_MAGIC >> 16) & 0xFFu))
#define AE_STR_MAGIC_B3 ((unsigned)((AETHER_STRING_MAGIC >> 24) & 0xFFu))
#define AE_STR_FIELDS_TEXT_(...) #__VA_ARGS__
#define AE_STR_FIELDS_TEXT(...) AE_STR_FIELDS_TEXT_(__VA_ARGS__)

/* #2292: defined with the constant rename, used by the symbol catalog. */
static const char* const_public_name(const ASTNode* cd);

/* Codegen's names live in the compiler's intern table (aether_intern in
 * ast.c, #2539): whole, and valid for the rest of the process. */
const char* cg_intern_n(const char* s, size_t n) { return aether_intern_n(s, n); }
const char* cg_intern(const char* s) { return aether_intern_n(s, strlen(s)); }

const char* cg_internf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const char* r = aether_internv(fmt, ap);
    va_end(ap);
    return r;
}

/* Set of struct names declared `extern struct Name @c_import`.
 * aetherc does not emit typedefs for these because the C header owns the
 * layout. Some headers, such as <time.h> for `struct tm`, also do not ship
 * `typedef struct Name Name;`, so bare `Name*` is not portable. */
static char** g_c_import_struct_names = NULL;
static int g_c_import_struct_count = 0;
static int g_c_import_struct_capacity = 0;

void aether_register_c_import_struct(const char* name) {
    if (!name) return;
    for (int i = 0; i < g_c_import_struct_count; i++) {
        if (strcmp(g_c_import_struct_names[i], name) == 0) return;
    }
    if (g_c_import_struct_count >= g_c_import_struct_capacity) {
        int new_capacity = g_c_import_struct_capacity ? g_c_import_struct_capacity * 2 : 8;
        char** grown = (char**)realloc(g_c_import_struct_names,
            (size_t)new_capacity * sizeof(char*));
        if (!grown) {
            fprintf(stderr, "aetherc: out of memory registering @c_import struct\n");
            exit(1);
        }
        g_c_import_struct_names = grown;
        g_c_import_struct_capacity = new_capacity;
    }
    char* copy = strdup(name);
    if (!copy) {
        fprintf(stderr, "aetherc: out of memory registering @c_import struct\n");
        exit(1);
    }
    g_c_import_struct_names[g_c_import_struct_count++] = copy;
}

int aether_is_c_import_struct(const char* name) {
    if (!name) return 0;
    for (int i = 0; i < g_c_import_struct_count; i++) {
        if (strcmp(g_c_import_struct_names[i], name) == 0) return 1;
    }
    return 0;
}

/* #2561: the imported types the header defines as unions
 * (`extern union Name @c_import`), registered beside the structs. */
static char** g_c_import_union_names = NULL;
static int g_c_import_union_count = 0;

void aether_register_c_import_union(const char* name) {
    aether_register_c_import_struct(name);
    char** grown = (char**)realloc(g_c_import_union_names,
                                   (size_t)(g_c_import_union_count + 1) * sizeof(char*));
    char* copy = name ? strdup(name) : NULL;
    if (!grown || !copy) {
        fprintf(stderr, "aetherc: out of memory registering @c_import union\n");
        exit(1);
    }
    g_c_import_union_names = grown;
    g_c_import_union_names[g_c_import_union_count++] = copy;
}

/* The C tag an Aether struct type is spelled with where a tag is needed
 * (`sizeof`, a pointer to an imported type): `union` for an imported union,
 * `struct` for everything else. A union spelled `struct` is a tag mismatch
 * clang rejects (#2561). */
const char* aether_c_tag(const char* name) {
    for (int i = 0; name && i < g_c_import_union_count; i++) {
        if (strcmp(g_c_import_union_names[i], name) == 0) return "union";
    }
    return "struct";
}

/* An `extern struct` / `extern union` the header defines. */
int aether_is_c_import_annotation(const char* annotation) {
    return annotation && (strcmp(annotation, "extern_c_import") == 0 ||
                          strcmp(annotation, "extern_c_import_union") == 0);
}

/* ---- #891 @c_struct typed overlay registry ---------------------------------
 * A @c_struct is a pure-Aether typed lens over a raw `ptr`: each field carries
 * an explicit byte offset and a type, and field access lowers to a
 * width-correct mem_get_* and mem_set_* at that offset (NOT a C `->field`, so no C
 * struct is declared or #include'd). Killing the hand-picked-width footgun
 * (#868) is the point: the accessor width is DERIVED from the field type.
 *
 * `width` is a short token naming the mem accessor family: "byte", "int16",
 * "uint16", "int", "uint32", "long", "u64", "float32", "float64", "ptr".
 * A field whose `nested` names another @c_struct is a sub-overlay: `a.b.c`
 * adds the offsets and resolves the leaf width. */
typedef struct { char* name; char* width; long offset; char* nested; } CStructField;
typedef struct { char* name; CStructField* fields; int nfields; int cap; } CStructDef;
static CStructDef* g_cstructs = NULL;
static int g_cstruct_count = 0, g_cstruct_cap = 0;

static CStructDef* cstruct_find(const char* name) {
    if (!name) return NULL;
    for (int i = 0; i < g_cstruct_count; i++)
        if (strcmp(g_cstructs[i].name, name) == 0) return &g_cstructs[i];
    return NULL;
}

int aether_is_c_struct_overlay(const char* name) {
    return cstruct_find(name) != NULL;
}

void aether_register_c_struct(const char* name) {
    if (!name || cstruct_find(name)) return;
    if (g_cstruct_count >= g_cstruct_cap) {
        int nc = g_cstruct_cap ? g_cstruct_cap * 2 : 8;
        CStructDef* g = (CStructDef*)realloc(g_cstructs, (size_t)nc * sizeof(CStructDef));
        if (!g) { fprintf(stderr, "aetherc: OOM registering @c_struct\n"); exit(1); }
        g_cstructs = g; g_cstruct_cap = nc;
    }
    CStructDef* d = &g_cstructs[g_cstruct_count++];
    d->name = strdup(name); d->fields = NULL; d->nfields = 0; d->cap = 0;
}

void aether_c_struct_add_field(const char* sname, const char* fname,
                               const char* width, long offset, const char* nested) {
    CStructDef* d = cstruct_find(sname);
    if (!d) return;
    if (d->nfields >= d->cap) {
        int nc = d->cap ? d->cap * 2 : 8;
        CStructField* f = (CStructField*)realloc(d->fields, (size_t)nc * sizeof(CStructField));
        if (!f) { fprintf(stderr, "aetherc: OOM adding @c_struct field\n"); exit(1); }
        d->fields = f; d->cap = nc;
    }
    CStructField* f = &d->fields[d->nfields++];
    f->name = strdup(fname);
    f->width = width ? strdup(width) : NULL;
    f->offset = offset;
    f->nested = nested ? strdup(nested) : NULL;
}

/* Given a member-access chain `root.f1.f2...fN` whose ultimate receiver is a
 * @c_struct overlay pointer, return that root receiver node and set `*path`
 * to the dotted field path ("f1.f2...fN"), interned. Returns NULL if the
 * chain's root receiver is not a @c_struct overlay pointer (caller falls
 * back to ordinary member access). `macc` must be an AST_MEMBER_ACCESS node.
 * The whole path, however deep (#2539): 32 links and 256 bytes were kept,
 * and a cut path resolved to another field's offset or to none. */
ASTNode* aether_c_struct_chain(ASTNode* macc, const char** path) {
    *path = "";
    if (!macc || macc->type != AST_MEMBER_ACCESS) return NULL;
    size_t len = 0;
    int n = 0;
    ASTNode* cur = macc;
    while (cur && cur->type == AST_MEMBER_ACCESS && cur->value && cur->child_count > 0) {
        len += strlen(cur->value) + 1;
        n++;
        cur = cur->children[0];
    }
    if (!cur || !cur->node_type || cur->node_type->kind != TYPE_PTR ||
        !cur->node_type->element_type ||
        cur->node_type->element_type->kind != TYPE_STRUCT ||
        !cur->node_type->element_type->struct_name ||
        !aether_is_c_struct_overlay(cur->node_type->element_type->struct_name))
        return NULL;
    /* The links run from the last field to the first: fill from the end. */
    char* out = (char*)aether_xrealloc(NULL, len + 1);
    size_t end = len ? len - 1 : 0;
    out[end] = '\0';
    ASTNode* link = macc;
    for (int i = 0; i < n; i++, link = link->children[0]) {
        size_t pl = strlen(link->value);
        end -= pl;
        memcpy(out + end, link->value, pl);
        if (i + 1 < n) out[--end] = '.';
    }
    *path = cg_intern(out);
    free(out);
    return cur;
}

/* Predicate: is this member-access node a write/read against a @c_struct
 * overlay (its chain root is an overlay pointer)? */
int aether_c_struct_overlay_lhs(ASTNode* macc) {
    const char* path;
    return aether_c_struct_chain(macc, &path) != NULL;
}

/* Resolve `struct.field` (field may be a dotted chain for nested overlays)
 * to a (cumulative offset, leaf width token). Returns 1 on success. */
int aether_c_struct_resolve(const char* sname, const char* field,
                            long* out_offset, const char** out_width) {
    CStructDef* d = cstruct_find(sname);
    if (!d || !field) return 0;
    long acc = 0;
    /* Segment by segment in place, each one a span of `field` (a 256-byte
     * copy cut a long path, #2539). */
    const char* seg = field;
    while (*seg) {
        const char* dot = strchr(seg, '.');
        size_t sl = dot ? (size_t)(dot - seg) : strlen(seg);
        CStructField* found = NULL;
        for (int i = 0; i < d->nfields; i++)
            if (strlen(d->fields[i].name) == sl && strncmp(d->fields[i].name, seg, sl) == 0) {
                found = &d->fields[i];
                break;
            }
        if (!found) return 0;
        acc += found->offset;
        if (dot) {
            /* must descend into a nested overlay */
            if (!found->nested) return 0;
            d = cstruct_find(found->nested);
            if (!d) return 0;
            seg = dot + 1;
        } else {
            if (found->nested) return 0;  /* leaf access on a nested field */
            *out_offset = acc;
            *out_width = found->width;
            return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * #1132 bitstruct registry.
 *
 * A bitstruct is a named layout over one unsigned integer. There is no C struct
 * and no C bitfield: `b.field` lowers to a shift/mask against the backing word,
 * and `b.field = v` to a read-modify-write. That is the whole reason the feature
 * exists — a C bitfield's signedness and allocation order are implementation-
 * defined (gcc makes `int x : 3` SIGNED, so 0b111 reads back as -1), which makes
 * C bitfields unusable for wire formats and is the bug this replaces.
 *
 * Fields are stored with their INCLUSIVE bit range; the parser has already
 * normalised `..<` to `..=` so nothing downstream cares which was written.
 * ------------------------------------------------------------------------- */
typedef struct { char* name; int lo; int hi; int is_bool; } BitStructField;
typedef struct {
    char* name;
    char* backing;        /* the C type of the storage word */
    BitStructField* fields;
    int nfields, cap;
} BitStructDef;
static BitStructDef* g_bitstructs = NULL;
static int g_bitstruct_count = 0, g_bitstruct_cap = 0;

static BitStructDef* bitstruct_find(const char* name) {
    if (!name) return NULL;
    for (int i = 0; i < g_bitstruct_count; i++)
        if (strcmp(g_bitstructs[i].name, name) == 0) return &g_bitstructs[i];
    return NULL;
}

int aether_is_bitstruct(const char* name) {
    return bitstruct_find(name) != NULL;
}

void aether_register_bitstruct(const char* name, const char* backing) {
    if (!name || bitstruct_find(name)) return;
    if (g_bitstruct_count >= g_bitstruct_cap) {
        int nc = g_bitstruct_cap ? g_bitstruct_cap * 2 : 8;
        BitStructDef* nb = realloc(g_bitstructs, (size_t)nc * sizeof(BitStructDef));
        if (!nb) return;
        g_bitstructs = nb;
        g_bitstruct_cap = nc;
    }
    BitStructDef* d = &g_bitstructs[g_bitstruct_count++];
    d->name = strdup(name);
    d->backing = strdup(backing ? backing : "unsigned char");
    d->fields = NULL;
    d->nfields = 0;
    d->cap = 0;
}

void aether_bitstruct_add_field(const char* sname, const char* fname,
                                int lo, int hi, int is_bool) {
    BitStructDef* d = bitstruct_find(sname);
    if (!d || !fname) return;
    if (d->nfields >= d->cap) {
        int nc = d->cap ? d->cap * 2 : 8;
        BitStructField* nf = realloc(d->fields, (size_t)nc * sizeof(BitStructField));
        if (!nf) return;
        d->fields = nf;
        d->cap = nc;
    }
    BitStructField* f = &d->fields[d->nfields++];
    f->name = strdup(fname);
    f->lo = lo;
    f->hi = hi;
    f->is_bool = is_bool;
}

/* Resolve `bitstruct.field` to its inclusive bit range. Returns 1 on success. */
int aether_bitstruct_resolve(const char* sname, const char* field,
                            int* out_lo, int* out_hi, int* out_is_bool,
                            const char** out_backing) {
    BitStructDef* d = bitstruct_find(sname);
    if (!d || !field) return 0;
    for (int i = 0; i < d->nfields; i++) {
        if (strcmp(d->fields[i].name, field) == 0) {
            if (out_lo)      *out_lo = d->fields[i].lo;
            if (out_hi)      *out_hi = d->fields[i].hi;
            if (out_is_bool) *out_is_bool = d->fields[i].is_bool;
            if (out_backing) *out_backing = d->backing;
            return 1;
        }
    }
    return 0;
}

/* The bitstruct name a member-access node reads from, or NULL if the base is not
 * a bitstruct-typed expression. Deliberately shallow: a bitstruct field is a
 * scalar, so there is no `a.b.c` chain to walk (unlike a @c_struct overlay). */
const char* aether_bitstruct_base_name(ASTNode* macc) {
    if (!macc || macc->type != AST_MEMBER_ACCESS || macc->child_count == 0) return NULL;
    ASTNode* base = macc->children[0];
    if (!base || !base->node_type) return NULL;
    if (base->node_type->kind != TYPE_BITSTRUCT) return NULL;
    return base->node_type->struct_name;
}

/* The all-ones mask for an inclusive [lo,hi] range, as an unsigned long long. */
unsigned long long aether_bitstruct_mask(int lo, int hi) {
    int width = hi - lo + 1;
    if (width >= 64) return ~0ULL;
    return ((1ULL << width) - 1ULL);
}

/* #891: map a @c_struct field type to the mem_get_* / set_* width token, the
 * compiler choosing the accessor (killing the hand-picked-width footgun). If
 * the field's type names another @c_struct, set *nested to that name and
 * return NULL (the field is a sub-overlay, addressed by offset only). */
const char* c_struct_field_width(Type* t, const char** nested) {
    if (nested) *nested = NULL;
    if (!t) return "long";
    switch (t->kind) {
        case TYPE_BYTE:
        case TYPE_UINT8:    return "byte";
        case TYPE_UINT16:   return "uint16";
        case TYPE_UINT32:   return "uint32";
        case TYPE_INT:      return "int";
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_DURATION: return "long";
        case TYPE_FLOAT:    return "float64";
        case TYPE_PTR:      return "ptr";
        case TYPE_STRUCT:
            /* A nested @c_struct field: addressed by offset, descended into. */
            if (t->struct_name && nested) { *nested = t->struct_name; return NULL; }
            return "long";
        default:            return "long";
    }
}

// Map Aether type to C typename for array element declarations.
// For arrays, the size goes after the name in C, so we need just the
// element type, not the full "T[N]" form that get_c_type produces.
const char* const_array_elem_c_type(Type* t) {
    if (!t) return "const char*";
    if (t->c_alias) return t->c_alias;
    switch (t->kind) {
        case TYPE_STRING:  return "char*";  // STRING type already includes 'const' in its c_type
        case TYPE_INT:     return "int";
        case TYPE_INT64:   return "int64_t";
        case TYPE_UINT64:  return "uint64_t";
        case TYPE_UINT32:  return "uint32_t";
        case TYPE_UINT16:  return "uint16_t";
        case TYPE_UINT8:   return "uint8_t";
        case TYPE_FLOAT:   return "double";
        case TYPE_LONGDOUBLE: return "long double";
        case TYPE_FLOAT32: return "float";
        case TYPE_F32X4:   return "AeF32x4";
        case TYPE_F64X2:   return "AeF64x2";
        case TYPE_I32X4:   return "AeI32x4";
        case TYPE_I64X2:   return "AeI64x2";
        case TYPE_I16X8:   return "AeI16x8";
        case TYPE_F32X8:   return "AeF32x8";
        case TYPE_I32X8:   return "AeI32x8";
        case TYPE_F64X4:   return "AeF64x4";
        case TYPE_I64X4:   return "AeI64x4";
        case TYPE_PTR:     return "void*";
        case TYPE_BYTE:    return "unsigned char";
        case TYPE_BOOL:    return "_Bool";
        /* A struct element is the struct's C type (`const PTS[] = [XY {...}]`). */
        case TYPE_STRUCT:  return get_c_type(t);
        default:           return "int";
    }
}

// Check if an AST tree uses sandbox builtins (sandbox_install, sandbox_push, spawn_sandboxed, etc.)
static int uses_sandbox(ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_FUNCTION_CALL && node->value) {
        if (strcmp(node->value, "sandbox_install") == 0 ||
            strcmp(node->value, "sandbox_uninstall") == 0 ||
            strcmp(node->value, "sandbox_push") == 0 ||
            strcmp(node->value, "sandbox_pop") == 0 ||
            strcmp(node->value, "spawn_sandboxed") == 0) {
            return 1;
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        if (uses_sandbox(node->children[i])) return 1;
    }
    return 0;
}

// Check if an AST node contains send expressions (for batch optimization)
int contains_send_expression(ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_SEND_FIRE_FORGET || node->type == AST_SEND_STATEMENT) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (contains_send_expression(node->children[i])) return 1;
    }
    return 0;
}

/* #3117: can `node`, a loop, keep its sends in a batch (delivered at the
 * loop's end, or 256 at a time)? Only when nothing in it can wait between two
 * sends or look at what a send did: it calls nothing, prints nothing, asks
 * nothing and reads no actor's state. A send, arithmetic, an assignment, a
 * branch and an inner loop are fine: the counting and fork-join shape the
 * batch exists for. A `return`, or a labeled `break` or `continue` (which can
 * leave for an enclosing loop), would leave the batch unflushed, and a
 * closure made in the loop runs outside it, so each keeps the loop out too.
 * A panic in the loop (a `panic`, an index, a division, a send to null)
 * needs no refusal: the open batch is in the unwind journal, and the unwind
 * to the `try` sends it and closes it (scheduler_send_batch_start, #3826). */
int loop_sends_without_waiting(ASTNode* node) {
    if (!node) return 1;
    switch (node->type) {
        case AST_FUNCTION_CALL: case AST_PRINT_STATEMENT: case AST_SEND_ASK:
        case AST_CLOSURE: case AST_RETURN_STATEMENT: case AST_RETURN_FROM:
            return 0;
        case AST_BREAK_STATEMENT: case AST_CONTINUE_STATEMENT:
            if (node->value) return 0;
            break;
        case AST_MEMBER_ACCESS:
            if (node->child_count > 0 && node->children[0] && node->children[0]->node_type &&
                node->children[0]->node_type->kind == TYPE_ACTOR_REF)
                return 0;
            break;
        default:
            break;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (!loop_sends_without_waiting(node->children[i])) return 0;
    }
    return 1;
}

// Tree-shake of merged-but-unused stdlib functions runs around typecheck
// (module_mark_unreachable before it, module_sweep_unreachable after it,
// #2613); see aether_module.c. Codegen no longer needs a separate pass;
// by this point the AST only contains functions the user actually reaches.

static int is_inlineable_scalar(int type_kind) {
    switch (type_kind) {
        case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_DURATION: case TYPE_PTR:
            return 1;
        default:
            return 0;
    }
}

// Returns the field name if msg has exactly one scalar field that fits in intptr_t
// (eligible for inline encoding), or NULL otherwise.  Inline messages skip heap
// allocation entirely — the field value is stored in Message.payload_int.
const char* get_single_int_field(MessageDef* msg_def) {
    if (!msg_def || !msg_def->fields) return NULL;
    MessageFieldDef* field = msg_def->fields;
    if (field->next != NULL) return NULL;
    /* #3142: an owned pointer goes in the payload, which a drop releases. */
    if (field->owned) return NULL;
    return is_inlineable_scalar(field->type_kind) ? field->name : NULL;
}

/* The C struct of a message (#2517). The .c and the embedding header
 * (--emit-header) both write it from here and nowhere else, so a C host
 * reads the offsets the generated code wrote. The order packs the fields by
 * alignment (#3773): after the 4-byte `_message_id` that is always first,
 * the 4-byte fields, then the 2-byte and the 1-byte ones, which fill the
 * rest of the first 8 bytes, then the 8-byte and pointer fields, then
 * wider ones; declaration order within each. The padding is then at most
 * the bytes before the first 8-aligned field and the tail. Ranked by kind,
 * `{ a: long, b: byte, c: long }` was 32 bytes, past the 28 a message
 * carries inline (AETHER_MSG_INLINE_BYTES), so each send allocated; by
 * alignment it is 24. A field whose layout type_layout_of does not know
 * ranks with the 8-byte ones. Returns the number of fields written to
 * `out`, which holds at least msg_def->child_count. */
static int message_field_rank(ASTNode* program, ASTNode* field) {
    LayoutTarget tgt;
    TypeLayout l;
    layout_target_default(&tgt);
    if (!field->node_type || !type_layout_of(field->node_type, program, &tgt, &l)) return 3;
    switch (l.align) {
        case 4: return 0;
        case 2: return 1;
        case 1: return 2;
        case 8: return 3;
        default: return l.align < 8 ? 3 : 4;
    }
}

int message_struct_fields(ASTNode* program, ASTNode* msg_def, ASTNode** out) {
    int n = 0;
    for (int rank = 0; rank < 5; rank++) {
        for (int i = 0; i < msg_def->child_count; i++) {
            ASTNode* field = msg_def->children[i];
            if (field && field->type == AST_MESSAGE_FIELD && field->value &&
                message_field_rank(program, field) == rank) {
                out[n++] = field;
            }
        }
    }
    return n;
}

/* The C type of a message field in that struct. The lone int of an
 * inline-payload message travels in Message.payload_int, so it is declared
 * intptr_t, that field's width. */
const char* message_field_c_type(ASTNode* msg_def, ASTNode* field) {
    if (!field->node_type) return "int";
    if (field->node_type->kind == TYPE_INT) {
        int ints = 0, others = 0;
        for (int i = 0; i < msg_def->child_count; i++) {
            ASTNode* f = msg_def->children[i];
            if (f && f->type == AST_MESSAGE_FIELD && f->node_type) {
                if (f->node_type->kind == TYPE_INT) ints++;
                else others++;
            }
        }
        if (ints == 1 && others == 0) return "intptr_t";
    }
    return get_c_type(field->node_type);
}

/* The lines between the braces of a message struct, one per field, at
 * `indent` levels of four spaces. */
static void emit_message_struct_body(ASTNode* program, ASTNode* msg_def, FILE* out, int indent) {
    ASTNode** fields = (ASTNode**)malloc((size_t)(msg_def->child_count + 1) * sizeof(ASTNode*));
    int n = fields ? message_struct_fields(program, msg_def, fields) : 0;
    for (int level = 0; level < indent; level++) fprintf(out, "    ");
    fprintf(out, "int _message_id;\n");
    /* #3847: which `ptr` fields hold a box the send made (message_box_slot). */
    int boxed = message_box_bytes(msg_def);
    if (boxed > 0) {
        for (int level = 0; level < indent; level++) fprintf(out, "    ");
        fprintf(out, "unsigned char _ae_boxed[%d];\n", boxed);
    }
    for (int i = 0; i < n; i++) {
        for (int level = 0; level < indent; level++) fprintf(out, "    ");
        if (type_is_sized_array(fields[i]->node_type))
            fprintf(out, "%s;\n", c_member_decl(fields[i]->node_type, fields[i]->value));
        else
            fprintf(out, "%s %s;\n", message_field_c_type(msg_def, fields[i]), fields[i]->value);
    }
    free(fields);
}

/* Take ownership of a node codegen built itself. Such nodes hang off the
 * defer stack or a rewritten statement, never off the program AST, so
 * free_ast_node(program) does not reach them (#1667). */
void codegen_own_node(CodeGenerator* gen, ASTNode* node) {
    if (!gen || !node) return;
    if (gen->synthesised_count == gen->synthesised_cap) {
        int cap = gen->synthesised_cap ? gen->synthesised_cap * 2 : 32;
        ASTNode** grown = (ASTNode**)realloc(gen->synthesised_nodes,
                                             (size_t)cap * sizeof(ASTNode*));
        if (!grown) return;   /* the node stays alive; losing the free beats losing the node */
        gen->synthesised_nodes = grown;
        gen->synthesised_cap = cap;
    }
    gen->synthesised_nodes[gen->synthesised_count++] = node;
}

CodeGenerator* create_code_generator(FILE* output) {
    /* Zeroed, so a field nothing below sets starts at 0, NULL or false, not
     * garbage. lib_actors (#2297) was one: aetherc sets it, and every codegen
     * unit test read whatever malloc left there (#2599). */
    CodeGenerator* gen = calloc(1, sizeof(CodeGenerator));
    gen->synthesised_nodes = NULL;
    gen->synthesised_count = 0;
    gen->synthesised_cap = 0;
    gen->uses_sandbox = 0;
    gen->output = output;
    gen->hoist_start = -1;   /* #2765: no statement is being emitted */
    gen->indent_level = 0;
    gen->actor_count = 0;
    gen->function_count = 0;
    gen->current_actor = NULL;
    gen->actor_state_vars = NULL;
    gen->state_var_count = 0;
    gen->state_self_alias = NULL;
    gen->message_registry = create_message_registry();
    gen->declared_vars = NULL;
    gen->declared_var_types = NULL;
    gen->hoist_scope_body = NULL;
    gen->declared_var_count = 0;
    gen->module_global_vars = NULL;
    gen->module_global_var_is_program = NULL;
    gen->module_global_var_is_string = NULL;
    gen->module_global_var_count = 0;
    strmap_init(&gen->module_global_var_by_name);
    gen->current_origin_module = NULL;
    gen->generating_lvalue = 0;  // Not generating lvalue by default
    gen->interp_as_printf = 0;  // Default: interp generates _aether_interp() not printf()
    gen->in_condition = 0;  // Not in condition by default
    gen->in_main_loop = 0;  // Not in main loop by default
    gen->in_main_function = 0;
    gen->emit_header = 0;
    gen->header_file = NULL;
    gen->header_path = NULL;
    gen->csrc_header_file = NULL;  /* #996 --emit=csrc */
    gen->csrc_catalog_file = NULL; /* #996 --emit=csrc */
    gen->csrc_capabilities = NULL; /* #996 --emit=csrc */
    gen->emit_exe = 1;
    gen->emit_lib = 0;
    gen->emit_main_target = NULL;
    strmap_init(&gen->generated_functions);
    strmap_init(&gen->actor_ptr_fields);
    gen->actor_ptr_fields_ready = 0;
    strmap_init(&gen->zeroed_box_memo);
    strmap_init(&gen->fault_members);
    // Initialize defer tracking
    gen->defer_count = 0;
    gen->scope_depth = 0;
    /* #1140: every defer is unconditional until a `defer try` / `defer catch`
     * says otherwise, and a bare scope exit is not a function outcome. The
     * stacks start empty and grow (cg_defer_room and its kin, #3574). */
    gen->defer_exit = DEFER_EXIT_PLAIN;
    gen->defer_err_slot = NULL;
    // Issue #501: try/catch frame-pop tracking
    gen->try_frame_depth = 0;
    gen->loop_nest_depth = 0;
    // #893: labeled break/continue tracking
    gen->next_loop_label_id = 0;
    gen->td_switch = NULL;
    gen->td_id = 0;
    gen->td_arm = -1;
    gen->next_td_id = 0;
    /* #2696: break targets */
    gen->switch_nest_depth = 0;
    gen->c_break_depth = 0;
    // Issue #501 follow-up: try-clobbered locals tracking
    gen->try_clobbered_vars = NULL;
    gen->try_clobbered_depths = NULL;
    gen->try_clobbered_var_count = 0;
    // Extern function parameter registry
    gen->extern_registry = NULL;
    gen->extern_registry_count = 0;
    gen->extern_registry_capacity = 0;
    strmap_init(&gen->extern_registry_index);
    // MSVC compat: counter for ask-operator temp variables
    gen->ask_temp_counter = 0;
    // #line-directive dedup state
    gen->last_line_file = NULL;
    gen->last_line_num = 0;
    gen->match_result_var = NULL;
    gen->match_result_opt = NULL;
    gen->match_result_own = NULL;
    gen->match_result_bound = NULL;
    gen->match_result_type = NULL;
    gen->match_result_string = 0;
    gen->match_result_struct = NULL;
    gen->match_result_replace = 0;
    gen->match_result_cell = NULL;
    gen->preempt_loops = 0;
    gen->own_deadlines = 0;
    gen->stack_check = 0;
    gen->null_check = 0;
    gen->series_collapse_off = 0;
    gen->in_string_closure = 0;
    gen->current_func_return_type = NULL;
    gen->return_from = NULL;
    gen->return_from_own_type = NULL;
    gen->current_function = NULL;
    gen->no_contracts = 0;
    gen->tuple_type_names = NULL;
    gen->tuple_type_count = 0;
    gen->tuple_type_capacity = 0;
    gen->opt_type_names = NULL;       // #340
    gen->opt_type_count = 0;
    gen->opt_type_capacity = 0;
    gen->static_str_bytes = NULL;     // #2520
    gen->static_str_lens = NULL;
    gen->static_str_names = NULL;     // #3890
    gen->static_str_count = 0;
    gen->static_str_capacity = 0;
    gen->static_str_used = NULL;
    gen->static_str_pos = -1;
    // Builder function registry
    gen->builder_funcs = NULL;
    gen->builder_func_count = 0;
    gen->builder_func_capacity = 0;
    gen->in_trailing_block = 0;
    gen->discard_call_node = NULL;
    gen->current_env_captures = NULL;
    gen->current_env_capture_count = 0;
    gen->current_alias_captures = NULL;
    gen->current_alias_capture_count = 0;
    gen->current_promoted_captures = NULL;
    gen->current_promoted_capture_count = 0;
    gen->promoted_funcs = NULL;
    gen->promoted_func_count = 0;
    gen->promoted_func_capacity = 0;
    // Builder function registry
    gen->builder_funcs_reg = NULL;
    gen->builder_func_reg_count = 0;
    gen->builder_func_reg_capacity = 0;
    // Bare-fn adapter registry
    gen->bare_fn_adapter_names = NULL;
    gen->bare_fn_adapter_count = 0;
    gen->bare_fn_adapter_capacity = 0;
    gen->order_fn_effects = NULL;
    gen->order_fn_effect_count = 0;
    gen->order_fn_effect_capacity = 0;
    gen->order_fn_index = NULL;
    gen->order_fn_index_cap = 0;
    // Closure support
    gen->closure_counter = 0;
    gen->closures = NULL;
    gen->closure_count = 0;
    gen->closure_capacity = 0;
    gen->closure_var_map = NULL;
    gen->closure_var_count = 0;
    gen->closure_var_scope = NULL;
    gen->closure_var_capacity = 0;
    // Heap string ownership tracking
    gen->heap_string_vars = NULL;
    gen->heap_string_var_count = 0;
    gen->heap_string_var_try_depths = NULL;
    gen->captured_string_params = NULL;
    gen->captured_string_param_count = 0;
    gen->zb_params = NULL;
    gen->zb_params_state = 0;
    gen->str_arrays = NULL;
    // `string?` heap-ownership tracking — same zero-init requirement as
    // the seq registry above (field-initialised, not calloc'd).
    // Typed fn-pointer locals
    gen->fnptr_locals = NULL;
    gen->fnptr_local_count = 0;
    gen->fnptr_local_capacity = 0;
    return gen;
}

/* Register an fn-pointer-typed local so call-site codegen can emit
 * the matching C function-pointer cast.  `sig` must be a TYPE_FUNCTION
 * with is_fnptr=1; ownership stays with the AST (we keep a borrow,
 * which is safe since the AST outlives codegen). */
void register_fnptr_local(CodeGenerator* gen, const char* name, Type* sig) {
    if (!gen || !name || !sig) return;
    /* Replace existing entry on shadow/reassign — most recent type
     * wins, matching scoping behaviour for local shadowing. */
    for (int i = 0; i < gen->fnptr_local_count; i++) {
        if (gen->fnptr_locals[i].name && strcmp(gen->fnptr_locals[i].name, name) == 0) {
            gen->fnptr_locals[i].signature = sig;
            return;
        }
    }
    if (gen->fnptr_local_count >= gen->fnptr_local_capacity) {
        int new_cap = gen->fnptr_local_capacity ? gen->fnptr_local_capacity * 2 : 8;
        gen->fnptr_locals = aether_xrealloc(gen->fnptr_locals,
            (size_t)new_cap * sizeof(*gen->fnptr_locals));
        gen->fnptr_local_capacity = new_cap;
    }
    gen->fnptr_locals[gen->fnptr_local_count].name = strdup(name);
    gen->fnptr_locals[gen->fnptr_local_count].signature = sig;
    gen->fnptr_local_count++;
}

/* #2130: the registry is per C function. It was never emptied, so a
 * module function's `fn`-typed parameter named `run` stayed registered
 * for the rest of the translation unit, and an unrelated program
 * function `run(name, steps)` called later was emitted as a call through
 * that parameter's type — `((void (*)(int, int, int, void*))&run)(..)` —
 * which the C compiler rejected, or miscompiled when the arity happened
 * to match. Called where a function, main or a receive handler starts;
 * a closure keeps its enclosing function's entries (a captured
 * fn-typed local is still called through its type inside the body). */
void clear_fnptr_locals(CodeGenerator* gen) {
    if (!gen) return;
    for (int i = 0; i < gen->fnptr_local_count; i++) {
        free(gen->fnptr_locals[i].name);
        gen->fnptr_locals[i].name = NULL;
    }
    gen->fnptr_local_count = 0;
}

/* Look up an fn-pointer local by name.  Returns the TYPE_FUNCTION
 * signature (with is_fnptr=1) or NULL if not registered. */
Type* lookup_fnptr_local(CodeGenerator* gen, const char* name) {
    if (!gen || !name) return NULL;
    for (int i = 0; i < gen->fnptr_local_count; i++) {
        if (gen->fnptr_locals[i].name && strcmp(gen->fnptr_locals[i].name, name) == 0) {
            return gen->fnptr_locals[i].signature;
        }
    }
    return NULL;
}

/* #2200: the signature of a module-level `var name: fn(...) -> R` (or a
 * `cfn`-typed one), the slot a GetProcAddress'd entry point is loaded into
 * once and called from everywhere. Such a global is an AST_CONST_DECLARATION
 * tagged "global_var"; it is never in the per-function local registry, so
 * without this a call through it was emitted bare (`gl_gen_buffers(1, ids)`
 * on a `void*`), which C rejects. NULL when `name` is not such a global. */
Type* lookup_fnptr_global(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->program || !name) return NULL;
    /* From the program index (#3499): asked for every call, a scan of the
     * program made codegen grow with the square of its size. */
    ProgramIndex* ix = program_index(gen->program);
    ASTNode* c = ix ? strmap_get(&ix->fn_globals, name) : NULL;
    return (c && is_fnptr_type(c->node_type)) ? c->node_type : NULL;
}

/* #2648: a module-level `const` of a typed fn-pointer type. It holds a
 * function's address, as a `var` of that type does (#2623): it is emitted
 * with the module vars, after the function prototypes (before them the
 * function was undeclared), and a call through it is a call through a
 * typed pointer (lookup_fnptr_global). */
int is_fnptr_const_decl(const ASTNode* cd) {
    return fn_const_decl(cd) && cd->node_type->is_fnptr;
}

/* #2648: a module-level `const` whose value is a function: a typed fn
 * pointer, or a closure (`const CB = label`, through its bare adapter).
 * Either names a function or its adapter, so it is emitted after them. */
int fn_const_decl(const ASTNode* cd) {
    return cd && cd->type == AST_CONST_DECLARATION && cd->node_type &&
           cd->node_type->kind == TYPE_FUNCTION &&
           !(cd->annotation && (strcmp(cd->annotation, "global_var") == 0 ||
                                strcmp(cd->annotation, "array_const") == 0));
}

CodeGenerator* create_code_generator_with_header(FILE* output, FILE* header, const char* header_path) {
    CodeGenerator* gen = create_code_generator(output);
    gen->emit_header = 1;
    gen->header_file = header;
    gen->header_path = header_path;
    return gen;
}

/* Everything a generator owns, not the generator itself: a heap one goes
 * through free_code_generator, a stack one (codegen_diagnose_ownership)
 * through this directly. */
void code_generator_release(CodeGenerator* gen) {
    if (gen) {
        program_index_reset();
        order_fn_effects_release(gen);   /* #2478 */
        clear_captured_string_params(gen);
        zb_params_free(gen);
        str_arrays_free(gen);   /* #2618 */
        free(gen->hoist_decls); /* #2765 */
        gen->hoist_decls = NULL;
        free(gen->defer_thunks);
        gen->defer_thunks = NULL;
        /* #3574: the defer, scope, loop and switch stacks. */
        free(gen->defer_stack);
        free(gen->defer_mode);
        free(gen->scope_defer_start);
        free(gen->loop_try_base);
        free((void*)gen->loop_label);
        free(gen->loop_label_scope);
        free(gen->loop_label_id);
        free(gen->loop_label_break_used);
        free(gen->loop_label_continue_used);
        free(gen->loop_step_in_body);
        free(gen->loop_td_id);
        free(gen->loop_td_node);
        free(gen->loop_c_depth);
        free(gen->switch_loop_depth);
        free(gen->switch_scope);
        free(gen->switch_try_base);
        free(gen->switch_c_depth);
        free(gen->switch_brk_id);
        free(gen->switch_brk_used);
        gen->defer_stack = NULL;
        gen->defer_mode = NULL;
        gen->scope_defer_start = NULL;
        gen->loop_try_base = gen->loop_label_scope = gen->loop_label_id = NULL;
        gen->loop_label = NULL;
        gen->loop_label_break_used = gen->loop_label_continue_used = NULL;
        gen->loop_step_in_body = gen->loop_td_id = gen->loop_c_depth = NULL;
        gen->loop_td_node = NULL;
        gen->switch_loop_depth = gen->switch_scope = gen->switch_try_base = NULL;
        gen->switch_c_depth = gen->switch_brk_id = gen->switch_brk_used = NULL;
        gen->defer_cap = gen->scope_cap = gen->loop_nest_cap = gen->switch_nest_cap = 0;
        free(gen->owned_thunks);   /* #3413: the names are interned */
        gen->owned_thunks = NULL;
        gen->owned_thunk_count = gen->owned_thunk_cap = 0;
        gen->hoist_decls_len = gen->hoist_decls_cap = 0;
        /* The emitted-typedef registries: one strdup'd name per distinct
         * tuple / optional / sum shape in the program (#1667). */
        for (int i = 0; i < gen->tuple_type_count; i++) {
            free(gen->tuple_type_names[i]);
        }
        free(gen->tuple_type_names);
        gen->tuple_type_names = NULL;
        gen->tuple_type_count = 0;
        gen->tuple_type_capacity = 0;
        for (int i = 0; i < gen->opt_type_count; i++) {
            free(gen->opt_type_names[i]);
        }
        free(gen->opt_type_names);
        gen->opt_type_names = NULL;
        gen->opt_type_count = 0;
        gen->opt_type_capacity = 0;
        own_reset();   /* #2921 */
        for (int i = 0; i < gen->static_str_count; i++) {   /* #2520 */
            free(gen->static_str_bytes[i]);
            free(gen->static_str_names[i]);   /* #3890 */
        }
        free(gen->static_str_bytes);
        free(gen->static_str_lens);
        free(gen->static_str_names);
        gen->static_str_names = NULL;
        free(gen->static_str_used);
        gen->static_str_used = NULL;
        gen->static_str_bytes = NULL;
        gen->static_str_lens = NULL;
        gen->static_str_count = 0;
        gen->static_str_capacity = 0;
        for (int i = 0; i < gen->synthesised_count; i++) {
            free_ast_node(gen->synthesised_nodes[i]);
        }
        /* The builder registry generate_program's pre-pass fills: one
         * strdup'd name and optional factory per `builder` function. */
        for (int i = 0; i < gen->builder_func_reg_count; i++) {
            free(gen->builder_funcs_reg[i].name);
            free(gen->builder_funcs_reg[i].factory);
        }
        free(gen->builder_funcs_reg);
        gen->builder_funcs_reg = NULL;
        gen->builder_func_reg_count = 0;
        gen->builder_func_reg_capacity = 0;
        /* The closure registry discover_closures builds (one strdup'd capture
         * name per capture, plus the parent scope name; capture_types point
         * into the typechecker's types and are not owned here) and the
         * per-scope promoted-name map compute_promoted_captures derives from
         * it. */
        for (int i = 0; i < gen->closure_count; i++) {
            for (int j = 0; j < gen->closures[i].capture_count; j++) {
                free(gen->closures[i].captures[j]);
            }
            free(gen->closures[i].captures);
            free(gen->closures[i].capture_types);
            free(gen->closures[i].parent_func);
        }
        free(gen->closures);
        gen->closures = NULL;
        gen->closure_count = 0;
        gen->closure_capacity = 0;
        /* Which closure literal a variable holds (closure_var_bind): a
         * strdup'd scope and name per entry. Nothing freed it, so every
         * compile of a program that binds a closure to a variable leaked
         * the table. */
        for (int i = 0; i < gen->closure_var_count; i++) {
            free(gen->closure_var_map[i].scope);
            free(gen->closure_var_map[i].var_name);
        }
        free(gen->closure_var_map);
        gen->closure_var_map = NULL;
        gen->closure_var_count = 0;
        gen->closure_var_capacity = 0;
        for (int i = 0; i < gen->promoted_func_count; i++) {
            for (int j = 0; j < gen->promoted_funcs[i].count; j++) {
                free(gen->promoted_funcs[i].names[j]);
            }
            free(gen->promoted_funcs[i].names);
            free(gen->promoted_funcs[i].func_name);
        }
        free(gen->promoted_funcs);
        gen->promoted_funcs = NULL;
        gen->promoted_func_count = 0;
        gen->promoted_func_capacity = 0;
        free(gen->synthesised_nodes);
        gen->synthesised_nodes = NULL;
        gen->synthesised_count = 0;
        gen->synthesised_cap = 0;
        if (gen->current_actor) free(gen->current_actor);
        if (gen->actor_state_vars) {
            for (int i = 0; i < gen->state_var_count; i++) {
                free(gen->actor_state_vars[i]);
            }
            free(gen->actor_state_vars);
        }
        /* #2210: the fn-pointer-local registry. clear_fnptr_locals frees the
         * strdup'd names between functions but the last function's entries and
         * the array itself outlive it; free both at teardown. (Exposed by the
         * fnptr codegen tests, which register a local a program without them
         * never did.) */
        if (gen->fnptr_locals) {
            for (int i = 0; i < gen->fnptr_local_count; i++) {
                free(gen->fnptr_locals[i].name);
            }
            free(gen->fnptr_locals);
        }
        if (gen->declared_var_types) {
            for (int i = 0; i < gen->declared_var_count; i++) {
                if (gen->declared_var_types[i]) free_type(gen->declared_var_types[i]);
            }
            free(gen->declared_var_types);
        }
        if (gen->declared_vars) {
            for (int i = 0; i < gen->declared_var_count; i++) {
                free(gen->declared_vars[i]);
            }
            free(gen->declared_vars);
        }
        strmap_free(&gen->declared_index);
        strmap_free(&gen->static_arrays);
        strmap_free(&gen->reads_index);
        if (gen->module_global_vars) {
            for (int i = 0; i < gen->module_global_var_count; i++) {
                free(gen->module_global_vars[i]);
            }
            free(gen->module_global_vars);
            free(gen->module_global_var_is_program);
            free(gen->module_global_var_is_string);
        }
        strmap_free(&gen->module_global_var_by_name);
        clear_heap_string_vars(gen);
        clear_captured_string_params(gen);
        clear_try_clobbered_vars(gen);  /* Issue #501 follow-up */
        if (gen->message_registry) {
            free_message_registry(gen->message_registry);
        }
        strmap_free(&gen->generated_functions);
        strmap_free(&gen->actor_ptr_fields);
        strmap_free(&gen->zeroed_box_memo);
        strmap_free(&gen->fault_members);
        if (gen->extern_registry) {
            for (int i = 0; i < gen->extern_registry_count; i++) {
                free(gen->extern_registry[i].name);
                free(gen->extern_registry[i].c_name);
                free(gen->extern_registry[i].params);
                free(gen->extern_registry[i].params_aether);
                free(gen->extern_registry[i].params_retain);
                free(gen->extern_registry[i].params_noescape);
                free(gen->extern_registry[i].params_holds);
                /* param_full's entries alias AST-owned Types; only the
                 * array is ours to free. */
                free(gen->extern_registry[i].param_full);
            }
            free(gen->extern_registry);
            strmap_free(&gen->extern_registry_index);
        }
    }
}

void free_code_generator(CodeGenerator* gen) {
    code_generator_release(gen);
    free(gen);
}

// Helper: check if variable was already declared in current function
int is_var_declared(CodeGenerator* gen, const char* var_name) {
    return strmap_get(&gen->declared_index, var_name) != NULL;
}

// #701: is `name` a module-level `var` global (a file-scope static)? Its
// index in the registry, or -1.
static int module_global_var_index(CodeGenerator* gen, const char* name) {
    if (!name) return -1;
    /* #3835: by the index, not a walk of the list; the names are deduped,
     * so the index holds the one slot the walk stopped at. */
    int i = (int)(intptr_t)strmap_get(&gen->module_global_var_by_name, name) - 1;
    if (i < 0 || i >= gen->module_global_var_count) return -1;
    /* The program's own globals are not a module's: in a function
     * merged from a module a bare `ok` is that function's local,
     * which C's scoping then shadows the program's `ok` with. Read
     * as the global, a module's `ok = file_delete_raw(path)` became
     * a store to the program's `var ok` (aether-ui
     * asks/aether-program-global-leaks-into-module-scope.md). */
    if (gen->module_global_var_is_program &&
        gen->module_global_var_is_program[i] && gen->current_origin_module)
        return -1;
    return i;
}

int is_module_global_var(CodeGenerator* gen, const char* name) {
    return module_global_var_index(gen, name) >= 0;
}

/* #3522: is `name` a module-level `var` declared `string`, the kind with a
 * lock of its own? By its declaration, not by how a read of it is typed: a
 * `ptr` var holding a string is the pointer it is (R4). */
int is_module_string_var(CodeGenerator* gen, const char* name) {
    int i = module_global_var_index(gen, name);
    return i >= 0 && gen->module_global_var_is_string &&
           gen->module_global_var_is_string[i] == MODULE_VAR_STRING;
}

/* #3568: is `name` a module-level `var` declared a slice, which has a lock
 * of its own as a string var does? (module_global_var_is_string holds the
 * kind of each var.) */
int is_module_slice_var(CodeGenerator* gen, const char* name) {
    int i = module_global_var_index(gen, name);
    return i >= 0 && gen->module_global_var_is_string &&
           gen->module_global_var_is_string[i] == MODULE_VAR_SLICE;
}

// Is `name` a state field of the actor being generated? A bare `name` in
// its handlers reads and writes `self->name`, so it is never a local to
// declare or hoist (#2505).
int is_actor_state_var(CodeGenerator* gen, const char* name) {
    if (!gen || !gen->current_actor || !name) return 0;
    for (int i = 0; i < gen->state_var_count; i++) {
        if (gen->actor_state_vars[i] && strcmp(gen->actor_state_vars[i], name) == 0) return 1;
    }
    return 0;
}

// #701: record a module-level `var` global name (deduped).
void register_module_global_var(CodeGenerator* gen, const char* name, int is_program,
                                int kind) {
    if (!name) return;
    if (strmap_has(&gen->module_global_var_by_name, name)) return;   /* #3835 */
    char** grown = realloc(gen->module_global_vars,
                           sizeof(char*) * (gen->module_global_var_count + 1));
    if (!grown) return;
    gen->module_global_vars = grown;
    unsigned char* flags = realloc(gen->module_global_var_is_program,
                                   (size_t)gen->module_global_var_count + 1);
    if (!flags) return;
    gen->module_global_var_is_program = flags;
    unsigned char* strs = realloc(gen->module_global_var_is_string,
                                  (size_t)gen->module_global_var_count + 1);
    if (!strs) return;
    gen->module_global_var_is_string = strs;
    flags[gen->module_global_var_count] = is_program ? 1 : 0;
    strs[gen->module_global_var_count] = (unsigned char)kind;
    gen->module_global_vars[gen->module_global_var_count++] = strdup(name);
    strmap_put(&gen->module_global_var_by_name, name,
               (void*)(intptr_t)gen->module_global_var_count);
}

// Helper: mark variable as declared in current function
/* Drop declared-var entries above `saved_count` (scope exit). The three
 * scope-restore sites used to truncate declared_var_count directly, which
 * leaked every strdup'd name declared inside the scope; in long-lived
 * hosts of the compiler (aetherc lsp reparses per keystroke) that grew
 * without bound. */
void truncate_declared_vars(CodeGenerator* gen, int saved_count) {
    for (int i = saved_count; i < gen->declared_var_count; i++) {
        /* A later slot of the name goes with this one: the slots go as a
         * suffix. */
        if ((intptr_t)strmap_get(&gen->declared_index, gen->declared_vars[i]) == i + 1)
            strmap_put(&gen->declared_index, gen->declared_vars[i], NULL);
        if ((intptr_t)strmap_get(&gen->static_arrays, gen->declared_vars[i]) == i + 1)
            strmap_put(&gen->static_arrays, gen->declared_vars[i], NULL);
        free(gen->declared_vars[i]);
        if (gen->declared_var_types && gen->declared_var_types[i]) {
            free_type(gen->declared_var_types[i]);
            gen->declared_var_types[i] = NULL;
        }
    }
    gen->declared_var_count = saved_count;
}

void mark_var_declared(CodeGenerator* gen, const char* var_name) {
    mark_var_declared_typed(gen, var_name, NULL);
}

/* #2124: record a hoisted local together with the type it was declared
 * with, so a later bare re-bind in another branch or loop body can be
 * checked against it (declared_var_type). */
void mark_var_declared_typed(CodeGenerator* gen, const char* var_name, Type* hoisted_type) {
    char** new_vars = realloc(gen->declared_vars, sizeof(char*) * (gen->declared_var_count + 1));
    if (!new_vars) return;
    gen->declared_vars = new_vars;
    Type** new_types = realloc(gen->declared_var_types, sizeof(Type*) * (gen->declared_var_count + 1));
    if (!new_types) return;
    gen->declared_var_types = new_types;
    gen->declared_vars[gen->declared_var_count] = strdup(var_name);
    gen->declared_var_types[gen->declared_var_count] = hoisted_type ? clone_type(hoisted_type) : NULL;
    if (!strmap_get(&gen->declared_index, var_name))
        strmap_put(&gen->declared_index, var_name, (void*)(intptr_t)(gen->declared_var_count + 1));
    gen->declared_var_count++;
}

Type* declared_var_type(CodeGenerator* gen, const char* var_name) {
    intptr_t at = (intptr_t)strmap_get(&gen->declared_index, var_name);
    return at && gen->declared_var_types ? gen->declared_var_types[at - 1] : NULL;
}

// Helper: clear declared vars (call at function start)
void clear_declared_vars(CodeGenerator* gen) {
    if (gen->declared_var_types) {
        for (int i = 0; i < gen->declared_var_count; i++) {
            if (gen->declared_var_types[i]) free_type(gen->declared_var_types[i]);
        }
        free(gen->declared_var_types);
        gen->declared_var_types = NULL;
    }
    if (gen->declared_vars) {
        for (int i = 0; i < gen->declared_var_count; i++) {
            free(gen->declared_vars[i]);
        }
        free(gen->declared_vars);
    }
    gen->declared_vars = NULL;
    gen->declared_var_types = NULL;
    gen->hoist_scope_body = NULL;
    gen->declared_var_count = 0;
    strmap_free(&gen->declared_index);
    strmap_init(&gen->declared_index);
    strmap_free(&gen->static_arrays);
    strmap_init(&gen->static_arrays);
}

/* #4294: `var_name`, a local `const NAMES[] = [...]`: declared, and static
 * storage, so a slice of it outlives the frame. */
void mark_static_array_declared(CodeGenerator* gen, const char* var_name) {
    mark_var_declared(gen, var_name);
    intptr_t slot = gen->declared_var_count;
    if ((intptr_t)strmap_get(&gen->declared_index, var_name) == slot)
        strmap_put(&gen->static_arrays, var_name, (void*)slot);
}

/* #4294: is `name` a local, a parameter or a closure's capture here: does
 * its storage end with the frame? */
static int name_is_in_frame(CodeGenerator* gen, const char* name) {
    if (is_var_declared(gen, name))
        return strmap_get(&gen->static_arrays, name) != strmap_get(&gen->declared_index, name);
    for (int i = 0; i < gen->current_env_capture_count; i++)
        if (gen->current_env_captures[i] && strcmp(gen->current_env_captures[i], name) == 0)
            return 1;
    return 0;
}

/* #4294: is `storage`, an array's value, in the running frame: a literal, a
 * local, a field or an element of one? */
static int storage_in_frame(CodeGenerator* gen, const ASTNode* storage) {
    if (!storage) return 0;
    while ((storage->type == AST_MEMBER_ACCESS || storage->type == AST_ARRAY_ACCESS) &&
           storage->child_count > 0 && storage->children[0]) {
        Type* ht = storage->children[0]->node_type;
        if (ht && (ht->kind == TYPE_PTR || ht->kind == TYPE_ACTOR_REF ||
                   (storage->type == AST_ARRAY_ACCESS && type_is_slice(ht))))
            return 0;
        storage = storage->children[0];
    }
    if (storage->type == AST_IDENTIFIER)
        return storage->value && name_is_in_frame(gen, storage->value);
    return storage->type != AST_NULL_LITERAL;
}

/* A slice over the array `storage`: the C before its pointer, which `))`
 * closes after its length. */
const char* slice_over_storage(CodeGenerator* gen, const ASTNode* storage) {
    /* #3072: a view of elements something else holds owns nothing. */
    return storage_in_frame(gen, storage) ? "aether_slice_in_frame(aether_slice_make("
                                          : "aether_slice_borrowed(aether_slice_make(";
}

/* #4300: the C array each literal a call was given stands in, by the number
 * slice ownership gave the literal (`frame_lit:<n>`). */
static const char** g_frame_literals = NULL;
static int g_frame_literals_n = 0;

void frame_literal_named(const ASTNode* lit, const char* c_name) {
    const char* at = lit->annotation ? strstr(lit->annotation, "frame_lit:") : NULL;
    if (!at) return;
    int id = atoi(at + strlen("frame_lit:"));
    if (id >= g_frame_literals_n) {
        int n = id + 64;
        g_frame_literals = (const char**)aether_xrealloc(g_frame_literals, (size_t)n * sizeof(char*));
        for (int i = g_frame_literals_n; i < n; i++) g_frame_literals[i] = NULL;
        g_frame_literals_n = n;
    }
    g_frame_literals[id] = c_name;
}

/* #4300: the arrays of the blocks a value leaves, which slice ownership named
 * at `marked` (`frame_of:row,#3`: locals, and literals by number), as the C
 * argument of the functions that copy what looks into them. NULL for none. */
const char* keep_spans(CodeGenerator* gen, const ASTNode* marked) {
    const char* p = marked && marked->annotation ? strstr(marked->annotation, "frame_of:") : NULL;
    if (!p) return NULL;
    p += strlen("frame_of:");
    const char* spans = "";
    int count = 0;
    while (*p && *p != ';') {
        int n = (int)strcspn(p, ",;");
        const char* arr = NULL;
        if (*p == '#') {
            int id = atoi(p + 1);
            arr = id < g_frame_literals_n ? g_frame_literals[id] : NULL;
        } else {
            const char* name = cg_internf("%.*s", n, p);
            arr = is_promoted_capture(gen, name) ? cg_internf("(*%s)", name) : safe_value_name(name);
        }
        if (arr) {
            spans = cg_internf("%s%s{ (const void*)&(%s), sizeof(%s) }", spans, count ? ", " : "", arr, arr);
            count++;
        }
        p += n;
        if (*p == ',') p++;
    }
    return count ? cg_internf("&(AetherSpans){ %d, 0, (const AetherSpan[]){ %s } }", count, spans)
                 : NULL;
}

/* #4294: in an actor's handler, is `place` one that outlives it: part of the
 * actor's state or of a module-level `var`, of another actor's state, through
 * its reference, or of what a pointer leads to, which the state may hold? A
 * function that stores a view of its own array there is refused (E0900). */
int place_outlives_handler(CodeGenerator* gen, const ASTNode* place) {
    if (!gen->current_actor) return 0;
    while (place && (place->type == AST_MEMBER_ACCESS || place->type == AST_ARRAY_ACCESS) &&
           place->child_count > 0) {
        place = place->children[0];
        Type* t = place ? place->node_type : NULL;
        if (t && (t->kind == TYPE_ACTOR_REF || t->kind == TYPE_PTR)) return 1;
    }
    return place && place->type == AST_IDENTIFIER && place->value &&
           !is_var_declared(gen, place->value) &&
           (is_actor_state_var(gen, place->value) || is_module_global_var(gen, place->value));
}

/* What a store into `place` copies of the frame's storage, as the `in` of
 * own_keep_call: NULL for nothing; all of it when the place outlives the
 * handler; the arrays of the blocks inside the place's own that slice
 * ownership marked it with (`frame_keep`, #4300), in any function. */
const char* place_keep(CodeGenerator* gen, const ASTNode* place) {
    if (!place) return NULL;
    if (place_outlives_handler(gen, place)) return "NULL";
    return annotation_has_marker(place->annotation, "frame_keep") ? keep_spans(gen, place) : NULL;
}

// Helper: check if variable currently holds a heap-allocated string
int is_heap_string_var(CodeGenerator* gen, const char* var_name) {
    for (int i = 0; i < gen->heap_string_var_count; i++) {
        if (strcmp(gen->heap_string_vars[i], var_name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Helper: mark variable as holding a heap-allocated string
void mark_heap_string_var(CodeGenerator* gen, const char* var_name) {
    if (is_heap_string_var(gen, var_name)) return;
    size_t n = (size_t)gen->heap_string_var_count + 1;
    char** new_vars = realloc(gen->heap_string_vars, sizeof(char*) * n);
    if (!new_vars) return;
    gen->heap_string_vars = new_vars;
    int* new_depths = realloc(gen->heap_string_var_try_depths, sizeof(int) * n);
    if (!new_depths) return;
    gen->heap_string_var_try_depths = new_depths;
    gen->heap_string_vars[gen->heap_string_var_count] = strdup(var_name);
    gen->heap_string_var_try_depths[gen->heap_string_var_count] = gen->try_frame_depth;
    gen->heap_string_var_count++;
}

// #2690: how many `try` bodies of the function enclosed the declaration of
// the heap-string local `var_name` (0 when it is not one).
int heap_string_var_try_depth(CodeGenerator* gen, const char* var_name) {
    for (int i = 0; var_name && i < gen->heap_string_var_count; i++) {
        if (strcmp(gen->heap_string_vars[i], var_name) == 0)
            return gen->heap_string_var_try_depths[i];
    }
    return 0;
}

// Set it, for a binding that shadows the one marked (an owning `catch`
// name); returns the depth it had.
int set_heap_string_var_try_depth(CodeGenerator* gen, const char* var_name, int depth) {
    for (int i = 0; var_name && i < gen->heap_string_var_count; i++) {
        if (strcmp(gen->heap_string_vars[i], var_name) == 0) {
            int old = gen->heap_string_var_try_depths[i];
            gen->heap_string_var_try_depths[i] = depth;
            return old;
        }
    }
    return 0;
}

// Helper: forget that a variable holds a heap-allocated string (a
// binding tracked only for one scope, e.g. an owning `catch` name).
void unmark_heap_string_var(CodeGenerator* gen, const char* var_name) {
    if (!gen || !var_name) return;
    for (int i = 0; i < gen->heap_string_var_count; i++) {
        if (strcmp(gen->heap_string_vars[i], var_name) == 0) {
            int last = gen->heap_string_var_count - 1;
            free(gen->heap_string_vars[i]);
            gen->heap_string_vars[i] = gen->heap_string_vars[last];
            gen->heap_string_var_try_depths[i] = gen->heap_string_var_try_depths[last];
            gen->heap_string_var_count--;
            return;
        }
    }
}

// Helper: clear heap string vars (call at function start)
void clear_heap_string_vars(CodeGenerator* gen) {
    if (gen->heap_string_vars) {
        for (int i = 0; i < gen->heap_string_var_count; i++) {
            free(gen->heap_string_vars[i]);
        }
        free(gen->heap_string_vars);
    }
    free(gen->heap_string_var_try_depths);
    gen->heap_string_vars = NULL;
    gen->heap_string_var_try_depths = NULL;
    gen->heap_string_var_count = 0;
}

void clear_captured_string_params(CodeGenerator* gen) {
    if (!gen) return;
    free(gen->captured_string_params);   /* the names are interned */
    gen->captured_string_params = NULL;
    gen->captured_string_param_count = 0;
}


// Normalise a callee name's dots to underscores. Used by every
// callee-name lookup in codegen — heap-string allowlist
// (codegen_stmt.c:is_heap_string_expr), builder-funcs registry
// (codegen_expr.c), extern param-type lookup
// (codegen_stmt.c:lookup_callee_param_kind). Source-level
// `"string.concat"` becomes `"string_concat"` so it matches the
// underscored form the registries are keyed on. The whole name, interned
// (#2539): a 256-byte copy cut a longer one, which then matched no
// definition, or the wrong one.
const char* codegen_normalise_callee(const char* raw) {
    if (!raw) return "";
    if (!strchr(raw, '.')) return raw;
    size_t n = strlen(raw);
    char* tmp = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i <= n; i++) tmp[i] = raw[i] == '.' ? '_' : raw[i];
    const char* r = cg_intern_n(tmp, n);
    free(tmp);
    return r;
}

// Helper: check if a function was already generated
int is_function_generated(CodeGenerator* gen, const char* func_name) {
    return strmap_has(&gen->generated_functions, func_name);
}

// Helper: mark a function as generated
void mark_function_generated(CodeGenerator* gen, const char* func_name) {
    strmap_put(&gen->generated_functions, func_name, NULL);
}

/* ---- the program index (#2007); see codegen_internal.h ---- */
static ProgramIndex g_program_index;

static void program_index_add_extern(ProgramIndex* ix, ASTNode* decl) {
    if (decl && decl->type == AST_EXTERN_FUNCTION && decl->value &&
        !strmap_has(&ix->externs, decl->value)) {
        strmap_put(&ix->externs, decl->value, decl);
    }
}

static void program_index_build(ProgramIndex* ix, ASTNode* program) {
    program_index_reset();
    ix->program = program;
    ix->child_count = program->child_count;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c) continue;
        /* #3499: the module `var`s and fn-pointer `const`s a call may go
         * through (lookup_fnptr_global), the first of each name. */
        ASTNode* g = (c->type == AST_EXPORT_STATEMENT && c->child_count > 0) ? c->children[0] : c;
        if (g && g->type == AST_CONST_DECLARATION && g->value &&
            ((g->annotation && strcmp(g->annotation, "global_var") == 0) || is_fnptr_const_decl(g)) &&
            !strmap_has(&ix->fn_globals, g->value))
            strmap_put(&ix->fn_globals, g->value, g);
        if (c->type == AST_STRUCT_DEFINITION && c->value && !strmap_has(&ix->structs, c->value))
            strmap_put(&ix->structs, c->value, c);
        if (c->type == AST_SUM_TYPE_DEF && c->value && !strmap_has(&ix->sums, c->value))
            strmap_put(&ix->sums, c->value, c);
        if ((c->type == AST_FUNCTION_DEFINITION || c->type == AST_BUILDER_FUNCTION) && c->value) {
            DefClauses* dc = strmap_get(&ix->defs, c->value);
            if (!dc) {
                dc = calloc(1, sizeof(DefClauses));
                if (!dc) continue;
                strmap_put(&ix->defs, c->value, dc);
            }
            if (dc->count >= dc->capacity) {
                int cap = dc->capacity ? dc->capacity * 2 : 2;
                ASTNode** nn = realloc(dc->nodes, sizeof(ASTNode*) * (size_t)cap);
                if (!nn) continue;
                dc->nodes = nn;
                dc->capacity = cap;
            }
            dc->nodes[dc->count++] = c;
            if (!dc->c_callback && is_c_callback(c)) dc->c_callback = c;
            /* #2897: the set a definition is one of, and which definition a
             * body belongs to, answered without a scan of the set or of the
             * program (fn_def_clause_set, def_of_body, fn_def_of_body). The
             * first definition in program order keeps a shared child, as
             * the scan found it. */
            char key[32];
            snprintf(key, sizeof(key), "%p", (void*)c);
            strmap_put(&ix->def_sets, key, dc);
            for (int k = 0; k < c->child_count; k++) {
                if (!c->children[k]) continue;
                snprintf(key, sizeof(key), "%p", (void*)c->children[k]);
                if (!strmap_has(&ix->def_children, key))
                    strmap_put(&ix->def_children, key, c);
            }
            /* The first annotated clause binds a set's symbol (#2664,
             * fn_c_callback_def). */
            if (is_c_callback(c) && !strmap_has(&ix->c_callbacks, c->value))
                strmap_put(&ix->c_callbacks, c->value, (void*)c_callback_symbol(c));
        } else if (c->type == AST_MAIN_FUNCTION) {
            if (!ix->main_fn) ix->main_fn = c;
        } else if (c->type == AST_EXTERN_FUNCTION) {
            program_index_add_extern(ix, c);
            if (c->value && !strmap_has(&ix->program_externs, c->value))
                strmap_put(&ix->program_externs, c->value, c);
            if (c->value && !c->origin_module && !strmap_has(&ix->unmerged_externs, c->value))
                strmap_put(&ix->unmerged_externs, c->value, c);
        } else if (c->type == AST_IMPORT_STATEMENT && c->value) {
            /* Imported modules' externs land as declarations in this TU too;
               they stay in the module's own AST (aether_module.c), so they
               are read from there. */
            AetherModule* mod_entry = module_find(c->value);
            ASTNode* mod_ast = mod_entry ? mod_entry->ast : NULL;
            if (!mod_ast) continue;
            for (int j = 0; j < mod_ast->child_count; j++) {
                ASTNode* d = mod_ast->children[j];
                program_index_add_extern(ix, d);
                if (d && d->type == AST_EXTERN_FUNCTION && d->value &&
                    !strmap_has(&ix->import_externs, d->value))
                    strmap_put(&ix->import_externs, d->value, d);
            }
        }
    }
    /* #2644: each clause of a set is a scope of its own, named by its node
     * (fn_scope_name); the closure analyses resolve the name per lookup. */
    for (int i = 0; i < strmap_count(&ix->defs); i++) {
        DefClauses* dc = strmap_value_at(&ix->defs, i);
        for (int k = 0; dc && dc->count > 1 && k < dc->count; k++) {
            char nm[64];
            snprintf(nm, sizeof(nm), "__clause_%p", (void*)dc->nodes[k]);
            strmap_put(&ix->clause_scopes, nm, dc->nodes[k]);
        }
    }
}

ProgramIndex* program_index(ASTNode* program) {
    if (!program) return NULL;
    if (g_program_index.program != program ||
        g_program_index.child_count != program->child_count) {
        program_index_build(&g_program_index, program);
    }
    return &g_program_index;
}

void program_index_reset(void) {
    ProgramIndex* ix = &g_program_index;
    for (int i = 0; i < strmap_count(&ix->defs); i++) {
        DefClauses* dc = strmap_value_at(&ix->defs, i);
        if (dc) { free(dc->nodes); free(dc); }
    }
    strmap_free(&ix->defs);
    strmap_free(&ix->externs);
    strmap_free(&ix->program_externs);
    strmap_free(&ix->unmerged_externs);
    strmap_free(&ix->import_externs);
    strmap_free(&ix->c_callbacks);
    strmap_free(&ix->clause_scopes);
    strmap_free(&ix->scope_nodes);
    strmap_free(&ix->scope_outers);
    ix->scopes_built = 0;
    strmap_free(&ix->def_children);
    strmap_free(&ix->def_sets);
    strmap_free(&ix->fn_globals);
    strmap_free(&ix->structs);
    strmap_free(&ix->sums);
    ix->program = NULL;
    ix->child_count = 0;
    ix->main_fn = NULL;
}

const DefClauses* program_index_clauses(ASTNode* program, const char* name) {
    ProgramIndex* ix = program_index(program);
    if (!ix || !name) return NULL;
    return strmap_get(&ix->defs, name);
}

static int calls_by_name(ASTNode* n, const char* name) {
    if (!n) return 0;
    if (n->type == AST_FUNCTION_CALL && n->value && strcmp(n->value, name) == 0) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (calls_by_name(n->children[i], name)) return 1;
    return 0;
}

int program_fn_calls_itself(ASTNode* program, ASTNode* func) {
    ProgramIndex* ix = program_index(program);
    if (!ix || !func || !func->value) return 0;
    DefClauses* dc = strmap_get(&ix->defs, func->value);
    if (!dc || dc->count != 1 || dc->nodes[0] != func) return 0;
    if (!dc->self_calls) dc->self_calls = calls_by_name(func, func->value) ? 2 : 1;
    return dc->self_calls == 2;
}

ASTNode* program_index_def_of_child(ASTNode* program, ASTNode* child) {
    ProgramIndex* ix = program_index(program);
    if (!ix || !child) return NULL;
    char key[32];
    snprintf(key, sizeof(key), "%p", (void*)child);
    ASTNode* def = strmap_get(&ix->def_children, key);
    /* The index is built once per program shape; a definition whose child
     * was replaced since is not answered from it (the callers scan). */
    for (int k = 0; def && k < def->child_count; k++)
        if (def->children[k] == child) return def;
    return NULL;
}

/* #2644: the clauses of the set `fn_def` is one of (`f(0) -> ...`, `f(n) ->
 * ...`), or NULL for a single definition. */
const DefClauses* fn_def_clause_set(ASTNode* program, ASTNode* fn_def) {
    if (!program || !fn_def || !fn_def->value) return NULL;
    const DefClauses* dc = program_index_clauses(program, fn_def->value);
    if (!dc || dc->count < 2) return NULL;
    /* #2897: membership from the index, not a scan of the set: asked for
     * each clause, and per name a clause's body reads, the scan made a
     * set's codegen grow with the square of its size. A definition renamed
     * since the index was built is no member of the set it names now. */
    char key[32];
    snprintf(key, sizeof(key), "%p", (void*)fn_def);
    ProgramIndex* ix = program_index(program);
    return (ix && strmap_get(&ix->def_sets, key) == dc) ? dc : NULL;
}

/* #2644: each clause of a set is a C function of its own, so it is a scope
 * of its own for the closure analyses (codegen_expr.c), which name a scope
 * by a string: a single definition by its name, a clause by its node, as a
 * hoisted closure is. Two clauses may bind one name to values of different
 * types, and a closure in one mutates its own clause's parameter. */
const char* fn_scope_name(ASTNode* program, ASTNode* fn) {
    if (!fn || !fn->value) return NULL;
    if (!fn_def_clause_set(program, fn)) return cg_intern(fn->value);
    return cg_internf("__clause_%p", (void*)fn);
}

/* The clause whose fn_scope_name is `scope`, or NULL. */
ASTNode* find_clause_by_scope_name(ASTNode* program, const char* scope) {
    if (!program || !scope || strncmp(scope, "__clause_", 9) != 0) return NULL;
    ProgramIndex* ix = program_index(program);
    return ix ? strmap_get(&ix->clause_scopes, scope) : NULL;
}

/* The static C function clause `clause` of its set is emitted as: its
 * position in the set and the set's C name (generate_combined_function). */
const char* clause_c_name(ASTNode* program, ASTNode* clause) {
    const DefClauses* dc = fn_def_clause_set(program, clause);
    int k = 0;
    while (dc && k < dc->count && dc->nodes[k] != clause) k++;
    return cg_internf("_aether_clause%d_%s", k, safe_c_name(clause->value));
}

// Helper: count how many function clauses exist with the same name
int count_function_clauses(ASTNode* program, const char* func_name) {
    const DefClauses* dc = program_index_clauses(program, func_name);
    return dc ? dc->count : 0;
}

// Helper: collect all function clauses with the same name
ASTNode** collect_function_clauses(ASTNode* program, const char* func_name, int* out_count) {
    const DefClauses* dc = program_index_clauses(program, func_name);
    if (!dc || dc->count == 0) {
        *out_count = 0;
        return NULL;
    }
    ASTNode** clauses = malloc(sizeof(ASTNode*) * (size_t)dc->count);
    if (!clauses) { *out_count = 0; return NULL; }
    memcpy(clauses, dc->nodes, sizeof(ASTNode*) * (size_t)dc->count);
    *out_count = dc->count;
    return clauses;
}

void indent(CodeGenerator* gen) {
    gen->indent_level++;
}

void unindent(CodeGenerator* gen) {
    if (gen->indent_level > 0) {
        gen->indent_level--;
    }
}

void print_indent(CodeGenerator* gen) {
    for (int i = 0; i < gen->indent_level; i++) {
        fprintf(gen->output, "    ");
    }
}

// ============================================================================
// Defer Implementation - Real LIFO execution at scope exit
// ============================================================================

// Push a deferred statement onto the stack (unconditional — fires at every exit).
void push_defer(CodeGenerator* gen, ASTNode* stmt) {
    push_defer_mode(gen, stmt, DEFER_ALWAYS);
}

/* #1140 — push a deferred statement with an explicit firing mode. Every
 * pre-existing caller (including all the compiler-synthesised cleanup carriers)
 * goes through push_defer above and so is DEFER_ALWAYS; only a user's
 * `defer try` / `defer catch` reaches here with anything else. */
void push_defer_mode(CodeGenerator* gen, ASTNode* stmt, DeferMode mode) {
    cg_defer_room(gen);
    gen->defer_mode[gen->defer_count] = mode;
    gen->defer_stack[gen->defer_count++] = stmt;
}

// Enter a new scope - remember where defers started for this scope
void enter_scope(CodeGenerator* gen) {
    cg_scope_room(gen);
    gen->scope_defer_start[gen->scope_depth] = gen->defer_count;
    gen->scope_depth++;
}

/* The stacks' slots `[used, cap)` doubled onto the heap, the new ones zero. */
static void* cg_stack_grow(void* v, int cap, int ncap, size_t size) {
    char* grown = (char*)aether_xrealloc(v, size * (size_t)ncap);
    memset(grown + size * (size_t)cap, 0, size * (size_t)(ncap - cap));
    return grown;
}

void cg_defer_room(CodeGenerator* gen) {
    if (gen->defer_count < gen->defer_cap) return;
    int ncap = gen->defer_cap ? gen->defer_cap * 2 : 64;
    gen->defer_stack = cg_stack_grow(gen->defer_stack, gen->defer_cap, ncap, sizeof(ASTNode*));
    gen->defer_mode = cg_stack_grow(gen->defer_mode, gen->defer_cap, ncap, sizeof(DeferMode));
    gen->defer_cap = ncap;
}

void cg_scope_room(CodeGenerator* gen) {
    if (gen->scope_depth < gen->scope_cap) return;
    int ncap = gen->scope_cap ? gen->scope_cap * 2 : 32;
    gen->scope_defer_start = cg_stack_grow(gen->scope_defer_start, gen->scope_cap, ncap, sizeof(int));
    gen->scope_cap = ncap;
}

void cg_loop_room(CodeGenerator* gen) {
    if (gen->loop_nest_depth < gen->loop_nest_cap) return;
    int cap = gen->loop_nest_cap, ncap = cap ? cap * 2 : 16;
    gen->loop_try_base = cg_stack_grow(gen->loop_try_base, cap, ncap, sizeof(int));
    gen->loop_label = cg_stack_grow((void*)gen->loop_label, cap, ncap, sizeof(char*));
    gen->loop_label_scope = cg_stack_grow(gen->loop_label_scope, cap, ncap, sizeof(int));
    gen->loop_label_id = cg_stack_grow(gen->loop_label_id, cap, ncap, sizeof(int));
    gen->loop_label_break_used = cg_stack_grow(gen->loop_label_break_used, cap, ncap, sizeof(int));
    gen->loop_label_continue_used =
        cg_stack_grow(gen->loop_label_continue_used, cap, ncap, sizeof(int));
    gen->loop_step_in_body = cg_stack_grow(gen->loop_step_in_body, cap, ncap, sizeof(int));
    gen->loop_td_id = cg_stack_grow(gen->loop_td_id, cap, ncap, sizeof(int));
    gen->loop_td_node = cg_stack_grow(gen->loop_td_node, cap, ncap, sizeof(ASTNode*));
    gen->loop_c_depth = cg_stack_grow(gen->loop_c_depth, cap, ncap, sizeof(int));
    gen->loop_nest_cap = ncap;
}

void cg_switch_room(CodeGenerator* gen) {
    if (gen->switch_nest_depth < gen->switch_nest_cap) return;
    int cap = gen->switch_nest_cap, ncap = cap ? cap * 2 : 16;
    gen->switch_loop_depth = cg_stack_grow(gen->switch_loop_depth, cap, ncap, sizeof(int));
    gen->switch_scope = cg_stack_grow(gen->switch_scope, cap, ncap, sizeof(int));
    gen->switch_try_base = cg_stack_grow(gen->switch_try_base, cap, ncap, sizeof(int));
    gen->switch_c_depth = cg_stack_grow(gen->switch_c_depth, cap, ncap, sizeof(int));
    gen->switch_brk_id = cg_stack_grow(gen->switch_brk_id, cap, ncap, sizeof(int));
    gen->switch_brk_used = cg_stack_grow(gen->switch_brk_used, cap, ncap, sizeof(int));
    gen->switch_nest_cap = ncap;
}

// Heap-string-exit-free defer carrier (issue #420 follow-up).
//
// `push_heap_string_exit_free_defers` (codegen_stmt.c) pushes an
// AST_EXPRESSION_STATEMENT whose annotation encodes the variable
// name as `"heap_string_exit_free:<name>"`. The defer-emit loops
// (here and in emit_all_defers) detect the prefix and
// render the release directly, without descending through
// generate_statement (the carrier's body is intentionally empty):
// the local leaves the unwind journal, its reference is released
// and it is left NULL, so a re-emitted scope-exit drain is
// idempotent. Returns 1 if the defer was a heap-exit-free
// carrier and was rendered; 0 otherwise (caller falls through to
// the standard `generate_statement` path).
static int try_emit_heap_string_exit_free(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "heap_string_exit_free:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* name = deferred->annotation + plen;
    if (!*name) return 0;
    print_indent(gen);
    fprintf(gen->output,
            "/* deferred */ aether_unwind_forget((const void*)&%s); "
            "aether_heap_str_free(%s); %s = NULL;\n", name, name, name);
    return 1;
}

/* #2798, #2843: the exit free of a string field read ahead of the call
 * that frees or keeps it, handed over to its temporary as it was read
 * (emit_string_field_handover_ahead). Annotation:
 *   "handover_exit_free:<flag>:<temporary>"
 * Fires only on an exit taken before the call runs: the call's own write
 * drops it (drop_defer). A borrowed one (STRING_FIELD_TAKEN) is released at
 * its block's every exit, the end of a loop's body included, and the flag
 * is cleared with it: the next pass's read releases the one before first
 * when the flag is set, and with the flag left set a loop released each
 * pass's string twice, the second time a reference some copy of it held
 * (a struct field set from it). */
/* A temporary that lives to its statement's end (call_returns_view): its
 * block releases it on every exit, and leaves it NULL for the next time the
 * block runs. Annotation: "scoped_temp_free:<name>". */
/* #3142: an owned local's release at its function's every exit, and left
 * holding nothing. Annotation: "owned_exit_drop:<name>:<C drop function>". */
static int try_emit_owned_exit_drop(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "owned_exit_drop:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* rest = deferred->annotation + plen;
    const char* sep = strchr(rest, ':');
    if (!sep || sep == rest || !sep[1]) return 0;
    /* The place's journal entry goes first, when it has one (#3406,
     * push_owned_place_drop: _aeo_<name> says so). */
    int nl = (int)(sep - rest);
    print_indent(gen);
    fprintf(gen->output,
            "/* deferred */ if (_aeo_%.*s) aether_unwind_forget((const void*)&%.*s); "
            "if (%.*s) { %s((void*)%.*s); %.*s = NULL; }\n",
            nl, rest, nl, rest, nl, rest, sep + 1, nl, rest, nl, rest);
    return 1;
}

static int try_emit_scoped_temp_free(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "scoped_temp_free:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* name = deferred->annotation + plen;
    print_indent(gen);
    /* #3570: at a return whose slice results may be views of it, released
     * only when each holds what it views (a counted view); an uncounted one
     * keeps it, as before, so it never dangles. */
    if (gen->scoped_free_guard)
        fprintf(gen->output, "/* deferred */ aether_unwind_forget((const void*)&%s); "
                "if (%s) aether_heap_str_free(%s); %s = NULL;\n", name, gen->scoped_free_guard,
                name, name);
    else
        fprintf(gen->output, "/* deferred */ aether_unwind_forget((const void*)&%s); "
                "aether_heap_str_free(%s); %s = NULL;\n", name, name, name);
    return 1;
}

/* #3568: a slice statement temporary (emit_slice_stmt_temp) released at its
 * block's every exit, and left empty for the next time the block runs.
 * Annotation: "scoped_slice_free:<name>". */
static int try_emit_scoped_slice_free(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "scoped_slice_free:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* name = deferred->annotation + plen;
    print_indent(gen);
    /* #3787: forgotten only when its value was journaled (`<name>_j`,
     * emit_slice_temp_set_close), and the token cleared with it. */
    fprintf(gen->output, "/* deferred */ aether_unwind_forget_tok(%s_j, (const void*)&%s); %s_j = 0; "
            "aether_slice_release(&%s);\n", name, name, name, name);
    return 1;
}

static int try_emit_handover_exit_free(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "handover_exit_free:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* rest = deferred->annotation + plen;
    const char* sep = strchr(rest, ':');
    if (!sep || sep == rest || !sep[1]) return 0;
    const char* flag = cg_intern_n(rest, (size_t)(sep - rest));
    print_indent(gen);
    fprintf(gen->output, "/* deferred */ aether_unwind_forget((const void*)&%s); "
            "if (%s) aether_heap_str_free((void*)%s); %s = 0;\n", sep + 1, flag, sep + 1, flag);
    return 1;
}

/* Struct-destructor defer carrier (#465). Annotation:
 *   "struct_destroy:<varname>:<StructName>"
 * Pushed by the struct-local-declaration site in codegen_stmt.c
 * for every local struct variable whose definition has at least
 * one heap-string field. The emitted defer calls the auto-
 * generated _aether_drop_<StructName>(&<varname>) function, which
 * releases every field that owns. */
static int try_emit_struct_destroy(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation) return 0;
    const char* prefix = "struct_destroy:";
    size_t plen = strlen(prefix);
    if (strncmp(deferred->annotation, prefix, plen) != 0) return 0;
    const char* rest = deferred->annotation + plen;
    /* Split "<varname>:<StructName>" on the last colon — struct
     * names don't contain colons, var names shouldn't either. */
    const char* sep = strchr(rest, ':');
    if (!sep || !sep[1]) return 0;
    size_t var_len = (size_t)(sep - rest);
    if (var_len == 0) return 0;
    const char* var_buf = cg_intern_n(rest, var_len);
    const char* struct_name = sep + 1;
    /* #2923: the place leaves the unwind journal on every exit. */
    print_indent(gen);
    fprintf(gen->output, "aether_unwind_forget((const void*)&%s);\n", var_buf);
    /* A local a `try` body writes is volatile (#2690). */
    print_indent(gen);
    fprintf(gen->output,
            "/* deferred */ %s(&%s);\n",
            struct_destroy_fn(struct_name, is_try_clobbered_var(gen, var_buf)), var_buf);
    return 1;
}

/* #2921: a composite local that owns its parts. Annotation "own_drop:<name>",
 * the local's type on the carrier: the place leaves the journal, then what
 * it holds is dropped. */
static int try_emit_own_drop(CodeGenerator* gen, ASTNode* deferred) {
    if (!deferred || !deferred->annotation ||
        strncmp(deferred->annotation, "own_drop:", 9) != 0) return 0;
    const char* name = deferred->annotation + 9;
    print_indent(gen);
    fprintf(gen->output, "aether_unwind_forget((const void*)&%s);\n", name);
    print_indent(gen);
    fprintf(gen->output, "/* deferred */\n");
    own_emit_part(gen, deferred->node_type, own_place_lvalue(deferred->node_type, name), OWN_DROP);
    return 1;
}

/* Builder-context pop carrier. Annotation: "builder_ctx_pop:<mark>", the
 * block's journaled depth (#3574).
 * emit_trailing_block_body pushes one as the first defer of every trailing
 * block's scope, right after the call site pushed the block's builder
 * context. Riding the defer stack means every way out of the block pops
 * exactly once, LIFO with the block's own defers: the fall-through end
 * (exit_scope), a `return` from anywhere inside it (emit_all_defers), and a
 * labeled or unlabeled break/continue to a loop outside it. A return used
 * to leave without popping, so a function returning from inside a block
 * leaked one context per call; at the stack's cap of 64 later pushes were
 * dropped and builder calls attached to a stale parent. Each way out also
 * takes the block's entry out of the unwind journal, which only a panic
 * past the block drains. */
static int try_emit_builder_ctx_pop(CodeGenerator* gen, ASTNode* deferred) {
    static const char prefix[] = "builder_ctx_pop:";
    if (!deferred || !deferred->annotation ||
        strncmp(deferred->annotation, prefix, sizeof(prefix) - 1) != 0)
        return 0;
    print_indent(gen);
    fprintf(gen->output, "aether_unwind_forget((const void*)&%s); _aether_ctx_pop();\n",
            deferred->annotation + sizeof(prefix) - 1);
    return 1;
}

/* #2791: the config of a builder call whose block is left before the
 * builder runs (a return, a break or continue out of it). Annotation
 * "builder_cfg_release:<config>:<release>", pushed by
 * emit_trailing_block_body after the context pop, so it runs first. The
 * block's natural end clears the config variable, since the builder then
 * takes the config; on any other way out nothing will, and the call
 * releases what its factory made. */
static int try_emit_builder_cfg_release(CodeGenerator* gen, ASTNode* deferred) {
    static const char prefix[] = "builder_cfg_release:";
    if (!deferred || !deferred->annotation ||
        strncmp(deferred->annotation, prefix, sizeof(prefix) - 1) != 0)
        return 0;
    /* Read in place (#3574): a copy of 512 bytes cut a long factory's
     * release name, and the C named a function that is not there. */
    const char* cfg = deferred->annotation + sizeof(prefix) - 1;
    const char* rel = strchr(cfg, ':');
    if (!rel) return 1;
    int cfg_len = (int)(rel - cfg);
    print_indent(gen);
    fprintf(gen->output, "if (%.*s) %s(%.*s);\n", cfg_len, cfg, rel + 1, cfg_len, cfg);
    return 1;
}

/* #1140 — should the defer at stack slot `i` fire at the exit currently being
 * emitted?
 *
 *   DEFER_ALWAYS  fires everywhere (this is every pre-existing defer, and every
 *                 compiler-synthesised cleanup carrier).
 *   DEFER_TRY     fires only on a successful return.
 *   DEFER_CATCH   fires only on an error return.
 *
 * A `break` / `continue` / plain scope exit is not a function outcome, so
 * neither conditional kind fires there. When the outcome is only known at run
 * time (the usual `return v, err` case), both kinds are emitted but each is
 * wrapped in a runtime test on the error slot — see emit_deferred_one. */
static int defer_fires_at_exit(CodeGenerator* gen, int i) {
    switch (gen->defer_mode[i]) {
        case DEFER_ALWAYS: return 1;
        case DEFER_TRY:
            return gen->defer_exit == DEFER_EXIT_SUCCESS ||
                   gen->defer_exit == DEFER_EXIT_RUNTIME;
        case DEFER_CATCH:
            return gen->defer_exit == DEFER_EXIT_ERROR ||
                   gen->defer_exit == DEFER_EXIT_RUNTIME;
    }
    return 1;
}

/* #1140 — emit one deferred statement, wrapping it in a runtime guard when the
 * exit's success/error outcome is not statically known. The guard uses exactly
 * the convention the rest of the compiler uses for "this result carries an
 * error": a non-NULL, non-empty error slot. Non-empty is read through
 * aether_string_data, since the slot holds either physical string shape and
 * indexing a refcounted one raw reads its magic header as content. */
static void emit_deferred_one(CodeGenerator* gen, int i) {
    ASTNode* deferred = gen->defer_stack[i];
    if (!deferred) return;

    DeferMode mode = gen->defer_mode[i];
    int guarded = (mode != DEFER_ALWAYS &&
                   gen->defer_exit == DEFER_EXIT_RUNTIME &&
                   gen->defer_err_slot != NULL);
    if (guarded) {
        print_indent(gen);
        fprintf(gen->output, "if (%s(%s && aether_string_data((const void*)%s)[0])) {\n",
                mode == DEFER_CATCH ? "" : "!",
                gen->defer_err_slot, gen->defer_err_slot);
        gen->indent_level++;
    }

    if (!try_emit_builder_ctx_pop(gen, deferred) &&
        !try_emit_builder_cfg_release(gen, deferred) &&
        !try_emit_heap_string_exit_free(gen, deferred) &&
        !try_emit_handover_exit_free(gen, deferred) &&   /* #2798 */
        !try_emit_scoped_temp_free(gen, deferred) &&
        !try_emit_scoped_slice_free(gen, deferred) &&     /* #3568 */
        !try_emit_owned_exit_drop(gen, deferred) &&        /* #3142 */
        !try_emit_struct_destroy(gen, deferred) &&
        !try_emit_cell_release(gen, deferred) &&
        !try_emit_own_drop(gen, deferred)) {               /* #2921 */
        /* A block of its own: the temporaries the statement holds are
         * dropped at its end. A plain defer leaves the journal first. */
        print_indent(gen);
        fprintf(gen->output, "/* deferred%s */ {\n",
                mode == DEFER_TRY ? " (try)" : mode == DEFER_CATCH ? " (catch)" : "");
        gen->indent_level++;
        const char* jctx = mode == DEFER_ALWAYS ? user_defer_ctx(deferred) : NULL;
        /* #3787: only an entry the registration wrote is forgotten. */
        if (jctx)
            print_line(gen, "aether_unwind_forget_tok(%s, (const void*)%s);",
                       user_defer_token(deferred), jctx);
        enter_scope(gen);
        generate_statement(gen, deferred);
        exit_scope(gen);
        gen->indent_level--;
        print_line(gen, "}");
    }

    if (guarded) {
        gen->indent_level--;
        print_indent(gen);
        fprintf(gen->output, "}\n");
    }
}

// Emit deferred statements for current scope only (in reverse order)
void emit_defers_for_scope(CodeGenerator* gen) {
    if (gen->scope_depth <= 0) return;

    int scope_start = gen->scope_defer_start[gen->scope_depth - 1];

    // Emit defers in LIFO order (reverse)
    for (int i = gen->defer_count - 1; i >= scope_start; i--) {
        if (!gen->defer_stack[i]) continue;
        if (!defer_fires_at_exit(gen, i)) continue;
        emit_deferred_one(gen, i);
    }
}

// #893: emit defers for every scope from the innermost down to (but NOT
// including) `floor_depth`. Labeled break/continue unwind multiple scopes at
// once — a `break L` exits every scope nested inside the scope that CONTAINS
// loop L — so the defers of all of them must run before the goto. `floor_depth`
// is the scope_depth that contains the labeled loop, recorded when the loop was
// entered. Emits only; it does not mutate scope/defer state, so the normal
// fall-through path still runs exit_scope for each scope as usual.
void emit_defers_through_scope(CodeGenerator* gen, int floor_depth) {
    if (gen->scope_depth <= 0) return;
    if (floor_depth < 0) floor_depth = 0;
    if (floor_depth >= gen->scope_depth) { emit_defers_for_scope(gen); return; }

    int scope_start = gen->scope_defer_start[floor_depth];
    for (int i = gen->defer_count - 1; i >= scope_start; i--) {
        if (!gen->defer_stack[i]) continue;
        if (!defer_fires_at_exit(gen, i)) continue;
        emit_deferred_one(gen, i);
    }
}

// Exit scope - emit defers and pop scope
void exit_scope(CodeGenerator* gen) {
    emit_defers_for_scope(gen);

    if (gen->scope_depth > 0) {
        // Pop all defers for this scope
        gen->defer_count = gen->scope_defer_start[gen->scope_depth - 1];
        gen->scope_depth--;
    }
}

// Emit ALL deferred statements (for return - unwinds entire function), in
// LIFO order across all scopes. Nothing is held back for the returned value:
// the return took a reference of its own to what it hands the caller (R3), so
// a returned closure local releases only its own reference here, and the cells
// and closures a returned closure captured are kept alive by the references
// its env took (#2019, #2494).
void emit_all_defers(CodeGenerator* gen) {
    for (int i = gen->defer_count - 1; i >= 0; i--) {
        if (!gen->defer_stack[i]) continue;
        /* #1140: skip the conditional defers that don't apply to this exit. */
        if (!defer_fires_at_exit(gen, i)) continue;
        emit_deferred_one(gen, i);
    }
}

// Drain any in-flight try-frame pops at a non-local exit inside a
// try body.  See issue #501.
//
// The AST_TRY_STATEMENT codegen emits `aether_try_pop()` at the
// natural end of the try body block.  A `return` (or any other
// non-fall-through exit) from inside the body bypasses that pop and
// leaks one panic frame per call; after AETHER_PANIC_MAX_DEPTH = 32
// calls the runtime aborts.  This helper fires one
// `aether_try_pop();` per live try frame so the runtime stack
// matches the codegen-state counter on entry to the next
// instruction.  The codegen-state counter is itself unchanged: it
// reflects lexical nesting, not runtime control flow.  In practice
// every call site is immediately followed by a `return ...;`, so
// the next instruction we care about is in the caller's frame.
//
// The catch handler is unaffected: AST_TRY_STATEMENT emits
// aether_try_pop() before the handler runs, and the codegen-state
// counter is back to caller's value while the handler is generated,
// so this helper correctly fires zero pops for returns inside catch.
void emit_try_pops_for_nonlocal_exit(CodeGenerator* gen) {
    if (!gen || gen->try_frame_depth <= 0) return;
    for (int i = 0; i < gen->try_frame_depth; i++) {
        print_indent(gen);
        fprintf(gen->output, "aether_try_pop();\n");
    }
}

// `break` / `continue` drain only try frames pushed inside the
// current loop body — frames pushed outside the loop survive a
// break/continue and must NOT be popped here.
void emit_try_pops_for_break_continue(CodeGenerator* gen) {
    if (!gen || gen->loop_nest_depth <= 0) return;
    int base = gen->loop_try_base[gen->loop_nest_depth - 1];
    int drop = gen->try_frame_depth - base;
    if (drop <= 0) return;
    for (int i = 0; i < drop; i++) {
        print_indent(gen);
        fprintf(gen->output, "aether_try_pop();\n");
    }
}

// ----------------------------------------------------------------------
// Issue #501 follow-up: try-clobbered locals tracking.
//
// A C local that's declared in an enclosing scope of a `setjmp` and
// modified between `setjmp` and `longjmp` has indeterminate value
// after longjmp unless declared `volatile`.  Aether's try/catch
// codegen emits `AETHER_SIGSETJMP` and `aether_panic` siglongjmps;
// vars assigned inside a try body that were declared OUTSIDE the
// body are at risk.  These helpers populate and query a per-
// function set of clobbered names; the AST_VARIABLE_DECLARATION
// codegen consults `is_try_clobbered_var` to decide whether to
// prefix the emitted C type with `volatile`.
// ----------------------------------------------------------------------

/* The deepest nesting of `try` bodies that writes `name`, counted from the
 * scope the set was marked for; 0 when no `try` body writes it. */
static int try_write_depth(CodeGenerator* gen, const char* name) {
    if (!gen || !name) return 0;
    for (int i = 0; i < gen->try_clobbered_var_count; i++) {
        if (gen->try_clobbered_vars[i] &&
            strcmp(gen->try_clobbered_vars[i], name) == 0) return gen->try_clobbered_depths[i];
    }
    return 0;
}

int is_try_clobbered_var(CodeGenerator* gen, const char* name) {
    return try_write_depth(gen, name) > 0;
}

static void mark_try_clobbered_var(CodeGenerator* gen, const char* name, int depth) {
    if (!gen || !name || depth <= 0) return;
    for (int i = 0; i < gen->try_clobbered_var_count; i++) {
        if (gen->try_clobbered_vars[i] && strcmp(gen->try_clobbered_vars[i], name) == 0) {
            if (depth > gen->try_clobbered_depths[i]) gen->try_clobbered_depths[i] = depth;
            return;
        }
    }
    size_t n = (size_t)gen->try_clobbered_var_count + 1;
    char** grown = realloc(gen->try_clobbered_vars, sizeof(char*) * n);
    if (!grown) return;
    gen->try_clobbered_vars = grown;
    int* depths = realloc(gen->try_clobbered_depths, sizeof(int) * n);
    if (!depths) return;
    gen->try_clobbered_depths = depths;
    gen->try_clobbered_vars[gen->try_clobbered_var_count] = strdup(name);
    gen->try_clobbered_depths[gen->try_clobbered_var_count] = depth;
    gen->try_clobbered_var_count++;
}

void clear_try_clobbered_vars(CodeGenerator* gen) {
    if (!gen) return;
    if (gen->try_clobbered_vars) {
        for (int i = 0; i < gen->try_clobbered_var_count; i++) {
            free(gen->try_clobbered_vars[i]);
        }
        free(gen->try_clobbered_vars);
    }
    free(gen->try_clobbered_depths);
    gen->try_clobbered_vars = NULL;
    gen->try_clobbered_depths = NULL;
    gen->try_clobbered_var_count = 0;
}

/* A closure body is emitted as a C function of its own while the set of
 * the scope that holds it may still be wanted, so it takes the set over
 * and gives it back. */
void save_try_clobbered_vars(CodeGenerator* gen, TryClobberedSet* saved) {
    saved->names = gen->try_clobbered_vars;
    saved->depths = gen->try_clobbered_depths;
    saved->count = gen->try_clobbered_var_count;
    gen->try_clobbered_vars = NULL;
    gen->try_clobbered_depths = NULL;
    gen->try_clobbered_var_count = 0;
}

void restore_try_clobbered_vars(CodeGenerator* gen, TryClobberedSet* saved) {
    clear_try_clobbered_vars(gen);
    gen->try_clobbered_vars = saved->names;
    gen->try_clobbered_depths = saved->depths;
    gen->try_clobbered_var_count = saved->count;
}

// Walk `body` looking for AST_TRY_STATEMENT nodes, and mark every
// variable name on the LHS of an assignment-shaped node inside a try
// body with how many try bodies enclose that write. A declaration
// emitted at a shallower depth (gen->try_frame_depth) is outside one
// of them and gets the volatile prefix (try_volatile_qual_for); one
// inside all of them lives and dies inside the innermost try body.
// Conservative: names, not bindings, so a same-named local elsewhere
// in the scope is volatile too.
// Helper: when `lhs` is an assignment LHS, find the bare variable
// name at its root and mark it as try-clobbered.  For:
//   x = ...           → mark "x"
//   x.field = ...     → mark "x"  (member access)
//   x[i] = ...        → mark "x"  (array index)
//   x.f.g = ...       → mark "x"  (nested member access)
//   x[i].f = ...      → mark "x"
// Conservative: marks the storage owner even when the LHS writes
// to a heap-allocated sub-object (where volatile wouldn't matter)
// — harmless, just slightly more `volatile` than strictly needed.
static void mark_lhs_root_var(CodeGenerator* gen, ASTNode* lhs, int depth) {
    while (lhs) {
        if (lhs->type == AST_IDENTIFIER && lhs->value) {
            mark_try_clobbered_var(gen, lhs->value, depth);
            return;
        }
        if (lhs->type == AST_MEMBER_ACCESS && lhs->child_count > 0) {
            lhs = lhs->children[0];
            continue;
        }
        if (lhs->type == AST_ARRAY_ACCESS && lhs->child_count > 0) {
            lhs = lhs->children[0];
            continue;
        }
        // Unrecognised LHS shape — give up (no var to mark).
        return;
    }
}

/* `node`, a node `depth` try bodies deep, may write a variable: mark it. */
static void mark_try_write(CodeGenerator* gen, ASTNode* node, int depth) {
    // AST_VARIABLE_DECLARATION carries `value` = var name.  This is
    // the shape the Aether parser emits for `x = expr` when `x` is
    // a bare identifier at statement scope.  Marked whether or not it
    // is the variable's first binding: a binding inside the try body
    // is declared at that depth, which the mark does not exceed.
    if (node->type == AST_VARIABLE_DECLARATION && node->value) {
        mark_try_clobbered_var(gen, node->value, depth);
    }
    // AST_ASSIGNMENT: an explicit re-assignment shape used by some
    // parser paths (struct-literal field-init for one; the general
    // `lhs = rhs` statement path goes via AST_BINARY_EXPRESSION,
    // see below).
    if (node->type == AST_ASSIGNMENT && node->child_count > 0 &&
        node->children[0]) {
        mark_lhs_root_var(gen, node->children[0], depth);
    }
    // AST_BINARY_EXPRESSION with op `=` / `+=` / `-=` / etc. — this
    // is the shape Aether's parser produces for a member-access or
    // array-index assignment like `b.val = 42` or `arr[i] = x`.
    // `parse_binary_expression` consumes the `=` token like any
    // other operator and builds a binary node; the statement layer
    // wraps it in AST_EXPRESSION_STATEMENT.
    if (node->type == AST_BINARY_EXPRESSION && node->value &&
        node->child_count >= 1) {
        const char* op = node->value;
        int is_assign =
            (op[0] == '=' && op[1] == '\0') ||
            (op[0] != '\0' && op[1] == '=' && op[2] == '\0' &&
             (op[0] == '+' || op[0] == '-' || op[0] == '*' ||
              op[0] == '/' || op[0] == '%' || op[0] == '&' ||
              op[0] == '|' || op[0] == '^'));
        if (is_assign) {
            mark_lhs_root_var(gen, node->children[0], depth);
        }
    }
    // AST_COMPOUND_ASSIGNMENT: the statement form `x op= y`. The target's
    // name is node->value; children[0] is the operator literal, which this
    // used to mark instead, so a variable changed by `+=` in a try body was
    // never made volatile and could read stale after an error unwound.
    if (node->type == AST_COMPOUND_ASSIGNMENT && node->value) {
        mark_try_clobbered_var(gen, node->value, depth);
    }
}

/* `node` is `depth` try bodies deep. A try statement's body is one deeper;
 * its catch clause runs once the frame is popped, at the try's own depth,
 * so a catch binding written in a `try` of its handler (#2739), or a local
 * declared in one try body and written in a nested one, is written deeper
 * than it is declared. */
static void walk_for_try_clobbered(CodeGenerator* gen, ASTNode* node, int depth) {
    if (!node) return;
    if (node->type == AST_TRY_STATEMENT && node->child_count >= 1) {
        walk_for_try_clobbered(gen, node->children[0], depth + 1);
        for (int i = 1; i < node->child_count; i++)
            walk_for_try_clobbered(gen, node->children[i], depth);
        return;
    }
    if (depth > 0) mark_try_write(gen, node, depth);
    for (int i = 0; i < node->child_count; i++) {
        walk_for_try_clobbered(gen, node->children[i], depth);
    }
}

void mark_try_clobbered_vars(CodeGenerator* gen, ASTNode* body) {
    if (!gen || !body) return;
    walk_for_try_clobbered(gen, body, 0);
}

// Returns "volatile " when `name` is written inside a try body nested
// deeper than the declaration being emitted: the try body that writes it
// is then not one the declaration is inside, and its setjmp sees the
// local after a panic. A declaration inside every try body that writes
// it lives and dies there. Returns "" otherwise.
const char* try_volatile_qual_for(CodeGenerator* gen, const char* name) {
    if (!gen || !name) return "";
    if (try_write_depth(gen, name) <= gen->try_frame_depth) return "";
    return "volatile ";
}

// The qualifier belongs to the variable, which for a pointer means after
// the `*`: `volatile const char* s` qualifies the characters and leaves the
// pointer itself free to sit in a register the longjmp restores, so a
// string stored before a panic was lost to the catch (#2618). An array of
// pointers is qualified the same way, element by element.
const char* volatile_decl_type(const char* vq, const char* c_type) {
    if (!vq || !vq[0] || !c_type) return c_type ? c_type : "";
    size_t n = strlen(c_type);
    if (n > 0 && c_type[n - 1] == '*') return cg_internf("%s volatile", c_type);
    return cg_internf("volatile %s", c_type);
}

// ============================================================================
// Header Generation Functions (for --emit-header)
// ============================================================================

// Convert filename to uppercase guard name (e.g., "counter.h" -> "COUNTER_H").
// Interned, whole: a guard cut at a fixed length made two long header names
// that share a prefix collide (#2539).
static const char* make_guard_name(const char* path) {
    const char* filename = path;
    // Find last path separator
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') filename = p + 1;
    }

    size_t n = strlen(filename);
    char* guard = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i < n; i++) {
        char c = filename[i];
        if (c == '.') guard[i] = '_';
        else if (c >= 'a' && c <= 'z') guard[i] = c - 32;  // toupper
        else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') guard[i] = c;
        else guard[i] = '_';
    }
    const char* r = cg_intern_n(guard, n);
    free(guard);
    return r;
}

void emit_header_prologue(CodeGenerator* gen, const char* guard_name) {
    if (!gen->header_file) return;

    const char* guard;
    if (guard_name) {
        guard = guard_name;
    } else if (gen->header_path) {
        guard = make_guard_name(gen->header_path);
    } else {
        guard = "AETHER_GENERATED_H";
    }

    fprintf(gen->header_file, "// Auto-generated by aetherc - DO NOT EDIT\n");
    fprintf(gen->header_file, "// Generated from Aether source for C embedding\n");
    fprintf(gen->header_file, "#ifndef %s\n", guard);
    fprintf(gen->header_file, "#define %s\n\n", guard);
    fprintf(gen->header_file, "#include <stdint.h>\n");
    fprintf(gen->header_file, "#include \"runtime/scheduler/multicore_scheduler.h\"\n");
    fprintf(gen->header_file, "#include \"runtime/actors/aether_send_message.h\"\n");
    fprintf(gen->header_file, "\n");
    fprintf(gen->header_file, "// Forward declarations\n");
}

void emit_header_epilogue(CodeGenerator* gen) {
    if (!gen->header_file) return;

    fprintf(gen->header_file, "\n#endif // header guard\n");
}

void emit_message_to_header(CodeGenerator* gen, ASTNode* msg_def) {
    if (!gen->header_file || !msg_def || !msg_def->value) return;

    const char* msg_name = msg_def->value;
    MessageDef* msg_entry = lookup_message(gen->message_registry, msg_name);
    int msg_id = msg_entry ? msg_entry->message_id : 0;

    fprintf(gen->header_file, "\n// Message: %s\n", msg_name);
    fprintf(gen->header_file, "#define MSG_%s %d\n", msg_name, msg_id);

    // The struct the generated .c declares, field for field (#2517).
    fprintf(gen->header_file, "typedef struct {\n");
    emit_message_struct_body(gen->program, msg_def, gen->header_file, 1);
    fprintf(gen->header_file, "} %s;\n", msg_name);
}

/* The AST of the message named `name` (exported or not), or NULL. */
ASTNode* find_message_definition(ASTNode* program, const char* name) {
    if (!program || !name) return NULL;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* def = program->children[i];
        if (def && def->type == AST_EXPORT_STATEMENT && def->child_count > 0) {
            def = def->children[0];
        }
        if (def && def->type == AST_MESSAGE_DEFINITION && def->value &&
            strcmp(def->value, name) == 0) {
            return def;
        }
    }
    return NULL;
}

/* #3847: the slot of field `name` among the `ptr` fields of message
 * definition `def`, in declaration order, or -1 when it is no `ptr` field. A
 * closure a send stores into a `ptr` field is boxed (emit_closure_into_ptr),
 * and the send marks that slot's bit in the message's `_ae_boxed`: the box is
 * the message's until a handler binds the field and takes it, and the
 * message's release gives back every box still marked, on whichever path the
 * message ends without its handler (a drop, a null target). A bare function
 * there is its code address and is never marked. */
int message_box_slot(ASTNode* def, const char* name) {
    int slot = 0;
    for (int i = 0; def && name && i < def->child_count; i++) {
        ASTNode* f = def->children[i];
        if (!f || f->type != AST_MESSAGE_FIELD || !f->value || !f->node_type ||
            f->node_type->kind != TYPE_PTR || tc_type_is_owned(f->node_type)) continue;
        if (strcmp(f->value, name) == 0) return slot;
        slot++;
    }
    return -1;
}

/* #3847: the bytes of `_ae_boxed` message definition `def` carries, one bit
 * per `ptr` field (message_box_slot), or 0 when it has none. */
int message_box_bytes(ASTNode* def) {
    int n = 0;
    for (int i = 0; def && i < def->child_count; i++) {
        ASTNode* f = def->children[i];
        if (f && f->type == AST_MESSAGE_FIELD && f->value && f->node_type &&
            f->node_type->kind == TYPE_PTR && !tc_type_is_owned(f->node_type)) n++;
    }
    return (n + 7) / 8;
}

/* #2921: does message `name` hold anything it owns: a string, a closure, a
 * struct or composite that owns, or a box its send made in a `ptr` field
 * (#3847, message_box_slot)? Its _aether_msg_release_<Msg> drops those once
 * the handler is done, and when no handler runs. */
int message_owns_fields(CodeGenerator* gen, const char* name) {
    ASTNode* def = gen->program ? find_message_definition(gen->program, name) : NULL;
    if (message_box_bytes(def) > 0) return 1;
    for (int i = 0; def && i < def->child_count; i++) {
        ASTNode* f = def->children[i];
        if (f && f->type == AST_MESSAGE_FIELD &&
            (own_part_owns(gen, f->node_type) || tc_type_is_owned(f->node_type)))   /* #3142 */
            return 1;
    }
    return 0;
}

/* #3142: the release of the owned pointer at `lv` (type `t`), when `t` is an
 * owned type: its drop function called on it unless it holds nothing, and
 * the place left holding nothing. Returns 1 when `t` is owned. */
int emit_owned_ptr_drop(CodeGenerator* gen, Type* t, const char* lv) {
    const char* drop = tc_owned_drop_c(t);
    if (!drop) return 0;
    print_indent(gen);
    fprintf(gen->output, "if (%s) { %s((void*)%s); %s = NULL; }\n", lv, drop, lv, lv);
    return 1;
}

/* #3142: does the program emit _aether_release_message, which its actors'
 * spawns store as release_message? Only with an actor to store it and a
 * message whose fields own something. */
int program_releases_messages(CodeGenerator* gen) {
    if (!gen->program) return 0;
    if (gen->releases_messages && gen->releases_messages_of == gen->program)
        return gen->releases_messages == 2;
    int actors = 0, owning = 0;
    for (int i = 0; i < gen->program->child_count && !(actors && owning); i++) {
        ASTNode* def = gen->program->children[i];
        if (def && def->type == AST_EXPORT_STATEMENT && def->child_count > 0) def = def->children[0];
        if (!def) continue;
        if (def->type == AST_ACTOR_DEFINITION) actors = 1;
        else if (def->type == AST_MESSAGE_DEFINITION && def->value &&
                 message_owns_fields(gen, def->value)) owning = 1;
    }
    gen->releases_messages = actors && owning ? 2 : 1;
    gen->releases_messages_of = gen->program;
    return actors && owning;
}

/* #3142: what a message's fields own, released when the message is dropped
 * instead of handled (its receiver dead, released, or without a handler for
 * it). One per program, switching on the ids its actors' dispatch reads, so
 * a receiver's own definitions always interpret the payload. */
static void emit_release_message_function(CodeGenerator* gen, ASTNode* program) {
    if (!program_releases_messages(gen)) return;
    print_line(gen, "/* A dropped message's owned fields, by type (#3142). */");
    print_line(gen, "static void _aether_release_message(int type, void* payload) {");
    indent(gen);
    print_line(gen, "switch (type) {");
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* def = program->children[i];
        if (def && def->type == AST_EXPORT_STATEMENT && def->child_count > 0) def = def->children[0];
        if (!def || def->type != AST_MESSAGE_DEFINITION || !def->value ||
            !message_owns_fields(gen, def->value)) continue;
        MessageDef* md = lookup_message(gen->message_registry, def->value);
        if (!md) continue;
        print_line(gen, "case %d: _aether_msg_release_%s((%s*)payload); break;",
                   md->message_id, def->value, def->value);
    }
    print_line(gen, "default: break;");
    print_line(gen, "}");
    unindent(gen);
    print_line(gen, "}");
    print_line(gen, "");
}

void emit_actor_to_header(CodeGenerator* gen, ASTNode* actor) {
    if (!gen->header_file || !actor || !actor->value) return;

    const char* actor_name = actor->value;

    fprintf(gen->header_file, "\n// Actor: %s\n", actor_name);
    fprintf(gen->header_file, "typedef struct %s %s;\n", actor_name, actor_name);
    fprintf(gen->header_file, "%s* spawn_%s(void);\n", actor_name, actor_name);

    // Generate typed send helpers for each message this actor handles
    // We look for receive handlers in the actor definition
    for (int i = 0; i < actor->child_count; i++) {
        ASTNode* child = actor->children[i];
        if (child && child->type == AST_RECEIVE_STATEMENT) {
            // Each handler arm in the receive statement: the message name
            // is on the arm's pattern (codegen_actor.c reads it the same
            // way); the arm itself carries none (#2517).
            for (int j = 0; j < child->child_count; j++) {
                ASTNode* handler = child->children[j];
                if (handler && handler->type == AST_RECEIVE_ARM && handler->child_count >= 1 &&
                    handler->children[0] && handler->children[0]->type == AST_MESSAGE_PATTERN &&
                    handler->children[0]->value) {
                    const char* msg_name = handler->children[0]->value;
                    MessageDef* msg_def = lookup_message(gen->message_registry, msg_name);
                    int msg_id = msg_def ? msg_def->message_id : 0;
                    ASTNode* msg_node = find_message_definition(gen->program, msg_name);
                    if (!msg_node) continue;

                    // A typed send helper. Its parameters are the fields in
                    // declaration order, with the C types of the struct
                    // (#2517); it sends the way the generated code does: a
                    // message of one inlineable scalar travels in
                    // Message.payload_int, any other in a copy of the struct.
                    fprintf(gen->header_file, "\nstatic inline void %s_%s(%s* actor",
                            actor_name, msg_name, actor_name);
                    for (int k = 0; k < msg_node->child_count; k++) {
                        ASTNode* field = msg_node->children[k];
                        if (field && field->type == AST_MESSAGE_FIELD && field->value) {
                            if (type_is_sized_array(field->node_type))
                                fprintf(gen->header_file, ", %s* %s",
                                        get_c_type(field->node_type->element_type), field->value);
                            else
                                fprintf(gen->header_file, ", %s %s",
                                        message_field_c_type(msg_node, field), field->value);
                        }
                    }
                    fprintf(gen->header_file, ") {\n");

                    const char* single_int = msg_def ? get_single_int_field(msg_def) : NULL;
                    if (single_int) {
                        fprintf(gen->header_file, "    Message msg = {0};\n");
                        fprintf(gen->header_file, "    msg.type = %d;\n", msg_id);
                        fprintf(gen->header_file, "    msg.payload_int = (intptr_t)%s;\n", single_int);
                        fprintf(gen->header_file, "    scheduler_send_remote((ActorBase*)actor, msg, -1);\n");
                    } else {
                        fprintf(gen->header_file, "    %s msg = { ._message_id = %d", msg_name, msg_id);
                        for (int k = 0; k < msg_node->child_count; k++) {
                            ASTNode* field = msg_node->children[k];
                            if (field && field->type == AST_MESSAGE_FIELD && field->value &&
                                !type_is_sized_array(field->node_type)) {
                                fprintf(gen->header_file, ", .%s = %s", field->value, field->value);
                            }
                        }
                        fprintf(gen->header_file, " };\n");
                        /* A fixed-size array is copied in: the helper's
                         * arguments are handed over, as its strings are. */
                        for (int k = 0; k < msg_node->child_count; k++) {
                            ASTNode* field = msg_node->children[k];
                            if (field && field->type == AST_MESSAGE_FIELD && field->value &&
                                type_is_sized_array(field->node_type)) {
                                fprintf(gen->header_file, "    memcpy(msg.%s, %s, sizeof(msg.%s));\n",
                                        field->value, field->value, field->value);
                            }
                        }
                        fprintf(gen->header_file, "    aether_send_message(actor, &msg, sizeof(msg));\n");
                    }
                    fprintf(gen->header_file, "}\n");
                }
            }
        }
    }
}

void print_line(CodeGenerator* gen, const char* format, ...) {
    print_indent(gen);

    va_list args;
    va_start(args, format);
    vfprintf(gen->output, format, args);
    va_end(args);

    fprintf(gen->output, "\n");
}

/* #3890: --file-prefix-map=OLD=NEW, the same idea as gcc's: a source path
 * that starts with OLD is written into the generated C with NEW in its
 * place. Paths reach the C as given (`#line`, `__FILE__`, a bounds check's
 * file, the --emit=lib describe tables), and an imported stdlib module's
 * path is wherever it was installed, so the same program compiled from two
 * directories, or against two install prefixes, gave two different C files.
 * Only what is written into the output is mapped; the compiler's own
 * diagnostics and its file lookups keep the real path. When more than one
 * OLD matches, the last one given wins, as with gcc. OLD matches whole
 * leading characters, so map "/src/x/" rather than "/src/x" to keep
 * "/src/xy" out. */
#define AE_PREFIX_MAP_MAX 16
static const char* g_prefix_old[AE_PREFIX_MAP_MAX];
static const char* g_prefix_new[AE_PREFIX_MAP_MAX];
static int g_prefix_count = 0;

int codegen_add_file_prefix_map(const char* spec) {
    const char* eq = spec ? strchr(spec, '=') : NULL;
    if (!eq || eq == spec || g_prefix_count >= AE_PREFIX_MAP_MAX) return 0;
    size_t n = (size_t)(eq - spec);
    char* old = (char*)aether_xrealloc(NULL, n + 1);
    memcpy(old, spec, n);
    old[n] = '\0';
    g_prefix_old[g_prefix_count] = old;
    g_prefix_new[g_prefix_count] = eq + 1;
    g_prefix_count++;
    return 1;
}

const char* codegen_output_path(const char* path) {
    if (!path || g_prefix_count == 0) return path;
    for (int i = g_prefix_count - 1; i >= 0; i--) {
        size_t n = strlen(g_prefix_old[i]);
        if (strncmp(path, g_prefix_old[i], n) == 0) {
            /* Interned for the rest of the compile, as the AST's paths are. */
            return cg_internf("%s%s", g_prefix_new[i], path + n);
        }
    }
    return path;
}

// Emit a `#line N "path"` directive when this node sits on a source
// line different from the last-emitted directive. Idempotent — back-
// to-back nodes on the same line trigger no output. NULL nodes,
// nodes without a source_file (synthetic), and nodes with line <= 0
// are silently skipped — codegen falls through to the previously
// active `#line`, which is safe because we always have one set by
// the start of the first real function. Path is emitted with `"`
// and `\\` escaped so paths containing those characters round-trip
// through the C preprocessor.
void codegen_maybe_emit_line(CodeGenerator* gen, const ASTNode* node) {
    if (!gen || !node) return;
    if (!node->source_file || node->line <= 0) return;
    if (gen->last_line_file &&
        node->line == gen->last_line_num &&
        strcmp(node->source_file, gen->last_line_file) == 0) {
        return;
    }
    /* A `#line` in the Aether source (docs/line-directive.md) names the
     * file and line the C's should, so a C compiler's diagnostic and a
     * debugger land where the generator's user wrote it; the prefix map
     * applies on top. The last-emitted check stays on the physical line. */
    const char* shown_file = node->source_file;
    int shown_line = node->line;
    aether_linemap_lookup(node->source_file, node->line, &shown_file, &shown_line);
    fprintf(gen->output, "#line %d \"", shown_line);
    for (const char* p = codegen_output_path(shown_file); *p; p++) {
        if (*p == '\\' || *p == '"') fputc('\\', gen->output);
        fputc(*p, gen->output);
    }
    fprintf(gen->output, "\"\n");
    gen->last_line_file = node->source_file;
    gen->last_line_num = node->line;
}

// Check if a name is a C/C++ reserved keyword OR a libc / POSIX symbol
// that would cause a link-time collision when emitted as a bare C
// function. Hits get prefixed with `ae_` by `safe_c_name` so the
// Aether-side identifier (e.g. `bind`) keeps its natural spelling
// while the C symbol becomes `ae_bind` and stays out of libc's way.
//
// Closes #436 facet B (flat C symbol namespace). The architectural
// goal — module-qualified codegen for every Aether function — is a
// larger refactor that breaks `--emit=lib` consumers who dlsym() for
// unprefixed names. The list-based mitigation here covers the
// concrete collision class (libc / POSIX symbols, the ones that
// actually cause linker breaks in practice) while preserving the
// existing C ABI surface. The Aether-side name resolution is
// unchanged; only the EMITTED C symbol is renamed when a collision
// is in flight.
//
// The list is curated from POSIX.1-2017 + common glibc/musl
// extensions. Categories:
//   - C/C++ reserved keywords (cannot be C identifiers at all)
//   - libc network sockets API (the class the issue called out)
//   - libc POSIX I/O (open / read / write / pipe / fcntl / ioctl)
//   - libc process control (fork / exec / wait / kill / signal)
//   - libc memory + dynamic linking
//   - libc string + stdio
//   - libc time + env
// Each category is delimited by a comment so future additions land
// in the right block.
static int cmp_c_name(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

/* A C11 <math.h> function: `name` itself, or its `float` (`f`) or
   `long double` (`l`) form, as `roundf` or `sqrtl` (#2526). The macros
   (isnan, signbit...) are listed too: a TU that includes <math.h> cannot
   define them either. */
static int c_math_function(const char* name) {
    static const char* math[] = {
        "acos", "asin", "atan", "atan2", "cos", "sin", "tan",
        "acosh", "asinh", "atanh", "cosh", "sinh", "tanh",
        "exp", "exp2", "expm1", "frexp", "ilogb", "ldexp",
        "log", "log10", "log1p", "log2", "logb", "modf", "scalbn", "scalbln",
        "cbrt", "fabs", "hypot", "pow", "sqrt",
        "erf", "erfc", "lgamma", "tgamma",
        "ceil", "floor", "nearbyint", "rint", "lrint", "llrint",
        "round", "lround", "llround", "trunc",
        "fmod", "remainder", "remquo", "copysign", "nan", "nextafter",
        "nexttoward", "fdim", "fmax", "fmin", "fma",
        "isnan", "isinf", "isfinite", "isnormal", "signbit", "fpclassify",
        NULL
    };
    size_t len = strlen(name);
    for (int i = 0; math[i]; i++) {
        size_t ml = strlen(math[i]);
        if (strncmp(name, math[i], ml) != 0) continue;
        if (len == ml) return 1;
        if (len == ml + 1 && (name[ml] == 'f' || name[ml] == 'l')) return 1;
    }
    return 0;
}

int is_c_reserved_word(const char* name) {
    static const char* reserved[] = {
        // ── C keywords ─────────────────────────────────────────
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while",
        // ── C99 / C11 keywords ─────────────────────────────────
        "_Alignas", "_Alignof", "_Atomic", "_Bool", "_Complex", "_Generic",
        "_Imaginary", "_Noreturn", "_Static_assert", "_Thread_local",
        // ── libc network sockets API (POSIX.1 + BSD) ───────────
        // This is the original #436 facet B trigger: an Aether
        // function literally named `bind` collides with libc's
        // `bind(2)` and the linker silently picks the wrong one.
        "socket", "bind", "listen", "accept", "connect", "shutdown",
        "send", "recv", "sendto", "recvfrom", "sendmsg", "recvmsg",
        "getsockname", "getpeername", "getsockopt", "setsockopt",
        "select", "poll", "epoll_create", "epoll_ctl", "epoll_wait",
        "kqueue", "kevent", "inet_pton", "inet_ntop",
        "gethostbyname", "getaddrinfo", "freeaddrinfo",
        // ── libc POSIX I/O ─────────────────────────────────────
        "open", "openat", "close", "read", "write", "pread", "pwrite",
        "readv", "writev", "lseek", "fcntl", "ioctl", "pipe", "pipe2",
        "dup", "dup2", "dup3", "fsync", "fdatasync", "sync",
        "mkdir", "mkdirat", "rmdir", "unlink", "unlinkat", "rename", "renameat",
        "link", "linkat", "symlink", "symlinkat", "readlink", "readlinkat",
        "chmod", "fchmod", "chown", "fchown", "lchown",
        "stat", "fstat", "lstat", "fstatat", "access", "faccessat",
        "truncate", "ftruncate", "umask",
        "fopen", "fclose", "freopen", "fread", "fwrite", "fseek", "ftell",
        "rewind", "fflush", "fileno", "feof", "ferror",
        "fprintf", "fscanf", "vfprintf", "vfscanf",
        "fgets", "fputs", "fgetc", "fputc", "ungetc",
        "getc", "putc", "getchar", "putchar",
        // ── libc process control ───────────────────────────────
        "fork", "vfork", "execl", "execlp", "execle",
        "execv", "execvp", "execve", "execveat",
        "wait", "waitpid", "waitid", "wait3", "wait4",
        "kill", "killpg", "raise", "signal", "sigaction", "sigprocmask",
        "alarm", "pause", "sleep", "usleep", "nanosleep",
        "getpid", "getppid", "gettid", "getsid", "getpgrp", "getpgid",
        "setpgid", "setsid", "setpgrp",
        "getuid", "geteuid", "getgid", "getegid",
        "setuid", "seteuid", "setgid", "setegid",
        "abort", "exit", "_exit", "_Exit", "atexit",
        // ── libc memory + dynamic linking ──────────────────────
        "malloc", "calloc", "realloc", "reallocarray", "free",
        "mmap", "munmap", "mremap", "mprotect", "madvise", "msync",
        "brk", "sbrk", "posix_memalign", "aligned_alloc", "valloc",
        "dlopen", "dlsym", "dlclose", "dlerror", "dladdr",
        // ── libc string + stdio + memory ops ───────────────────
        "strlen", "strnlen", "strcpy", "strncpy", "stpcpy", "stpncpy",
        "strcat", "strncat", "strcmp", "strncmp", "strcasecmp", "strncasecmp",
        "strchr", "strrchr", "strstr", "strdup", "strndup",
        "strtok", "strtok_r", "strtol", "strtoll", "strtoul", "strtoull",
        "strtod", "strtof", "strerror",
        "sprintf", "snprintf", "vsprintf", "vsnprintf",
        "sscanf", "vsscanf",
        "printf", "puts", "gets", "perror",
        "memcpy", "memmove", "memset", "memcmp", "memchr", "memrchr",
        // ── libc time + env + misc ─────────────────────────────
        "time", "clock", "gettimeofday", "clock_gettime", "clock_settime",
        "gmtime", "localtime", "mktime", "asctime", "ctime", "strftime",
        "difftime",
        "getenv", "setenv", "unsetenv", "putenv", "clearenv",
        "getcwd", "chdir", "fchdir", "system",
        /* #1993: the rest of <stdio.h>/<stdlib.h>/<string.h>, which the
           prelude includes. These are ORDINARY DOMAIN VERBS, which is what
           makes them worth listing: an undo pair is naturally written
           add/remove, a list editor has remove and index, a numeric helper
           has abs or div. Found by an aether-ui README snippet whose undo
           example was `|| { remove() }`, the obvious thing to write, which
           did not compile.

           A name absent from this list is not safe, it is LUCKY: it survives
           only while its signature happens to match libc's. `rand() -> int`
           compiles because that is libc's exact signature, and `rand(seed:
           int) -> int` does not. So these are listed regardless of whether
           any one probe collided. */
        "remove", "rename", "tmpfile", "tmpnam", "setbuf", "setvbuf",
        "getline", "getdelim", "fgetpos", "fsetpos", "clearerr",
        "abs", "labs", "llabs", "div", "ldiv", "lldiv",
        "rand", "srand", "random", "srandom",
        "qsort", "bsearch",
        "atoi", "atol", "atoll", "atof",
        "index", "rindex",
        /* #2526: the rest of the C11 library the program links. A user
           `floor(x: int) -> int` was emitted as a global `floor`, the link
           resolved libm's `floor` to it, and `math.floor(2.5)` called the
           user's function with a double. `log`, `round`, `pow` and the
           ctype predicates are as ordinary as the verbs above. The libm
           functions are listed once here; their `f` and `l` forms are
           matched by c_math_function below. */
        "scanf", "vscanf", "vprintf", "strtold", "strtoimax", "strtoumax",
        "strcoll", "strxfrm", "strspn", "strcspn", "strpbrk",
        "mblen", "mbtowc", "wctomb", "mbstowcs", "wcstombs",
        "quick_exit", "at_quick_exit", "timespec_get",
        "setjmp", "longjmp", "setlocale", "localeconv",
        "isalnum", "isalpha", "isblank", "iscntrl", "isdigit", "isgraph",
        "islower", "isprint", "ispunct", "isspace", "isupper", "isxdigit",
        "tolower", "toupper",
        /* The BSDs' <sys/types.h> (FreeBSD's, NetBSD's and OpenBSD's, which
           their <stdlib.h> includes; glibc's before 2.28) defines these as
           function-like macros, so a user `major(seg: string)` was rewritten
           by the preprocessor and did not compile. */
        "major", "minor", "makedev",
        /* #3806: <stdatomic.h>, which every generated program includes. Its
           generic functions are function-like macros, so a user
           `atomic_load(p: ptr) -> int` was rewritten by the preprocessor
           ("expected identifier before '__extension__'"); its types and
           memory_order constants are names a function or variable cannot
           take either. An imported module's function hid this, its C name
           carrying the module's prefix; `ae pad --verify`, which compiles a
           module alone, did not. */
        "atomic_init", "atomic_load", "atomic_load_explicit", "atomic_store",
        "atomic_store_explicit", "atomic_exchange", "atomic_exchange_explicit",
        "atomic_compare_exchange_strong", "atomic_compare_exchange_strong_explicit",
        "atomic_compare_exchange_weak", "atomic_compare_exchange_weak_explicit",
        "atomic_fetch_add", "atomic_fetch_add_explicit", "atomic_fetch_sub",
        "atomic_fetch_sub_explicit", "atomic_fetch_or", "atomic_fetch_or_explicit",
        "atomic_fetch_xor", "atomic_fetch_xor_explicit", "atomic_fetch_and",
        "atomic_fetch_and_explicit", "atomic_flag_test_and_set",
        "atomic_flag_test_and_set_explicit", "atomic_flag_clear",
        "atomic_flag_clear_explicit", "atomic_thread_fence", "atomic_signal_fence",
        "atomic_is_lock_free", "kill_dependency",
        "atomic_flag", "atomic_bool", "atomic_char", "atomic_schar", "atomic_uchar",
        "atomic_short", "atomic_ushort", "atomic_int", "atomic_uint", "atomic_long",
        "atomic_ulong", "atomic_llong", "atomic_ullong", "atomic_char16_t",
        "atomic_char32_t", "atomic_wchar_t", "atomic_int_least8_t",
        "atomic_uint_least8_t", "atomic_int_least16_t", "atomic_uint_least16_t",
        "atomic_int_least32_t", "atomic_uint_least32_t", "atomic_int_least64_t",
        "atomic_uint_least64_t", "atomic_int_fast8_t", "atomic_uint_fast8_t",
        "atomic_int_fast16_t", "atomic_uint_fast16_t", "atomic_int_fast32_t",
        "atomic_uint_fast32_t", "atomic_int_fast64_t", "atomic_uint_fast64_t",
        "atomic_intptr_t", "atomic_uintptr_t", "atomic_size_t", "atomic_ptrdiff_t",
        "atomic_intmax_t", "atomic_uintmax_t", "memory_order", "memory_order_relaxed",
        "memory_order_consume", "memory_order_acquire", "memory_order_release",
        "memory_order_acq_rel", "memory_order_seq_cst",
        /* Everything else the headers a generated program includes declare or
           define, on any target: a user `daylight(x: int)` met <time.h>'s
           variable everywhere, `mergesort` and `encrypt` met macOS's
           <stdlib.h> and <unistd.h>, `strrev` met MinGW's <string.h>, and
           `likely` the runtime's own macro. Mangled on every platform, so a
           program that builds on one builds on the others. Taken from the
           preprocessed output of a generated program for glibc, macOS, FreeBSD
           and MinGW-w64, each name kept that a function of another signature
           could not take. `environ` and `signgam` compile, and then stand in
           for the C library's variable. */
        "FILE", "LC_ID", "LPLC_ID", "P_ALL", "P_PGID", "P_PID", "SETJMP_FLOAT128",
        "a64l", "abort2", "abort_handler_s", "accessx_np", "accmode_t", "acct",
        "add_profil", "alloca", "arc4random", "arc4random_addrandom", "arc4random_buf",
        "arc4random_stir", "arc4random_uniform", "asctime_r", "asctime_s", "asprintf",
        "async_daemon", "atexit_b", "bcmp", "bcopy", "be16toh", "be32toh", "be64toh",
        "blkcnt_t", "blksize_t", "bsearch_b", "bsearch_s", "bzero", "c_caddr_t",
        "caddr_t", "cap_ioctl_t", "cap_rights_t", "cc_t", "cfgetispeed", "cfgetospeed",
        "cfmakeraw", "cfmakesane", "cfsetispeed", "cfsetospeed", "cfsetspeed",
        "cgetcap", "cgetclose", "cgetent", "cgetfirst", "cgetmatch", "cgetnext",
        "cgetnum", "cgetset", "cgetstr", "cgetustr", "check_utility_compat", "chroot",
        "clearerr_s", "clearerr_unlocked", "clock_getcpuclockid", "clock_getres",
        "clock_gettime_nsec_np", "clock_nanosleep", "clock_t", "clockid_t",
        "close_range", "closefrom", "confstr", "constraint_handler_t",
        "cookie_close_function_t", "cookie_io_functions_t", "cookie_read_function_t",
        "cookie_seek_function_t", "cookie_write_function_t", "copy_file_range",
        "cpu_set_t", "cpulevel_t", "cpuset", "cpuset_getaffinity", "cpuset_getid",
        "cpuset_setaffinity", "cpuset_setid", "cpuset_t", "cpusetid_t", "cpuwhich_t",
        "critical_t", "crypt", "crypt_get_format", "crypt_r", "crypt_set_format",
        "ct_rune_t", "ctermid", "ctermid_r", "ctime_r", "ctime_s", "daddr_t", "daemon",
        "daemonfd", "daylight", "dev_t", "devname", "devname_r", "div_t", "dprintf",
        "drand48", "drand48_r", "dysize", "eaccess", "ecvt", "ecvt_r", "encrypt",
        "endusershell", "environ", "erand48", "erand48_r", "errno", "errno_t",
        "exchangedata", "exect", "execvP", "execvpe", "explicit_bzero", "fchownat",
        "fchroot", "fcloseall", "fcvt", "fcvt_r", "fd_mask", "fd_set", "fdclose",
        "fdevname", "fdevname_r", "fdopen", "fds_bits", "feature_present",
        "feof_unlocked", "ferror_unlocked", "fexecve", "fflags_t", "fflagstostr",
        "fflush_unlocked", "ffs", "ffsctl", "ffsl", "ffsll", "fgetattrlist",
        "fgetc_unlocked", "fgetchar", "fgetln", "fgetpos64", "fgetwc", "fgetws",
        "fileno_unlocked", "fixpt_t", "flockfile", "fls", "flsl", "flsll", "flushall",
        "fmemopen", "fmtcheck", "fopen64", "fopen_s", "fopencookie", "fpathconf",
        "fpos_t", "fprintf_s", "fpurge", "fputc_unlocked", "fputchar", "fputs_unlocked",
        "fputwc", "fputws", "fread_s", "fread_unlocked", "freadlink", "freopen_s",
        "fropen", "fsblkcnt_t", "fscanf_s", "fsctl", "fseeko", "fseeko64",
        "fsetattrlist", "fsetpos64", "fsfilcnt_t", "fsid_t", "fsync_volume_np",
        "ftello", "ftello64", "ftime", "ftrylockfile", "funlinkat", "funlockfile",
        "funopen", "fwopen", "fwprintf", "fwprintf_s", "fwrite_unlocked", "fwscanf",
        "fwscanf_s", "gcvt", "getattrlist", "getattrlistat", "getattrlistbulk",
        "getbsize", "getc_unlocked", "getchar_unlocked", "getdate", "getdate_err",
        "getdirentriesattr", "getdomainname", "getdtablesize", "getentropy", "getenv_r",
        "getenv_s", "getgrouplist", "getgroups", "gethostid", "gethostname",
        "gethostuuid", "getiopolicy_np", "getloadavg", "getlogin", "getlogin_r",
        "getloginclass", "getmode", "getopt", "getosreldate", "getpagesize", "getpass",
        "getpeereid", "getpriority", "getprogname", "getresgid", "getresuid",
        "getrlimit", "getrusage", "gets_s", "getsgroups_np", "getsubopt",
        "getusershell", "getw", "getwc", "getwchar", "getwd", "getwgroups_np", "gid_t",
        "gmtime_r", "gmtime_s", "grantpt", "heapsort", "heapsort_b", "htobe16",
        "htobe32", "htobe64", "htole16", "htole32", "htole64", "htonl", "htonll",
        "htons", "id_t", "idtype_t", "ignore_handler_s", "in_addr_t", "in_port_t",
        "initgroups", "initstate", "initstate_r", "ino_t", "int16_t", "int32_t",
        "int64_t", "int8_t", "int_fast16_t", "int_fast32_t", "int_fast64_t",
        "int_fast8_t", "int_least16_t", "int_least32_t", "int_least64_t",
        "int_least8_t", "intmax_t", "intptr_t", "iruserok", "iruserok_sa", "isatty",
        "issetugid", "itoa", "jmp_buf", "jrand48", "jrand48_r", "kcmp", "key_t",
        "kpaddr_t", "ksize_t", "kssize_t", "kvaddr_t", "l64a", "l64a_r", "lcong48",
        "lcong48_r", "ldiv_t", "le16toh", "le32toh", "le64toh", "likely", "lldiv_t",
        "lltoa", "lltow", "locale_t", "localtime_r", "localtime_s", "lockf", "loff_t",
        "longjmperror", "lpathconf", "lrand48", "lrand48_r", "ltoa", "lwpid_t",
        "malloc_conf", "malloc_message", "malloc_type_aligned_alloc",
        "malloc_type_calloc", "malloc_type_free", "malloc_type_id_t",
        "malloc_type_malloc", "malloc_type_posix_memalign", "malloc_type_realloc",
        "malloc_type_valloc", "malloc_type_zone_calloc", "malloc_type_zone_free",
        "malloc_type_zone_malloc", "malloc_type_zone_memalign",
        "malloc_type_zone_realloc", "malloc_type_zone_valloc", "malloc_zone_t",
        "max_align_t", "mbstowcs_s", "mcontext_t", "memccpy", "memcpy_s", "memicmp",
        "memmem", "memmove_s", "mempcpy", "memset_explicit", "memset_pattern16",
        "memset_pattern4", "memset_pattern8", "memset_s", "mergesort", "mergesort_b",
        "mkdtemp", "mkdtempat_np", "mknod", "mkostemp", "mkostemps", "mkostempsat",
        "mkostempsat_np", "mkpath_np", "mkpathat_np", "mkstemp",
        "mkstemp_dprotected_np", "mkstemps", "mkstempsat_np", "mktemp", "mode_t",
        "mqd_t", "mrand48", "mrand48_r", "nfssvc", "nice", "nlink_t", "nlm_syscall",
        "nrand48", "nrand48_r", "ntohl", "ntohll", "ntohs", "off32_t", "off64_t",
        "off_t", "offsetof", "offtime", "offtime_r", "on_exit", "onexit", "onexit_t",
        "open_memstream", "optarg", "opterr", "optind", "optopt", "optreset",
        "pathconf", "pclose", "pid_t", "popen", "posix2time", "posix_openpt",
        "printf_s", "profil", "pselect", "psort", "psort_b", "psort_r",
        "pthread_addr_t", "pthread_attr_t", "pthread_barrier_t",
        "pthread_barrierattr_t", "pthread_cond_t", "pthread_condattr_t",
        "pthread_getugid_np", "pthread_key_t", "pthread_mutex_t", "pthread_mutexattr_t",
        "pthread_once_t", "pthread_rwlock_t", "pthread_rwlockattr_t",
        "pthread_setugid_np", "pthread_spinlock_t", "pthread_startroutine_t",
        "pthread_t", "pthreadmbcinfo", "ptrdiff_t", "ptsname", "ptsname_r",
        "putc_unlocked", "putchar_unlocked", "putw", "putwc", "putwchar", "qaddr_t",
        "qecvt", "qecvt_r", "qfcvt", "qfcvt_r", "qgcvt", "qsort_b", "qsort_r",
        "qsort_s", "quad_t", "radixsort", "rand_r", "random_r", "rcmd", "rcmd_af",
        "rcmdsh", "re_comp", "re_exec", "reallocf", "realpath", "reboot", "register_t",
        "renameatx_np", "renamex_np", "revoke", "rfork", "rfork_thread", "rlim_t",
        "rman_res_t", "rmtmp", "rpmatch", "rresvport", "rresvport_af", "rsize_t",
        "ru_first", "ru_last", "rune_t", "rusage_info_current", "rusage_info_t",
        "ruserok", "sa_handler", "sa_sigaction", "sbintime_t", "scanf_s",
        "sched_get_priority_max", "sched_get_priority_min", "sched_getaffinity",
        "sched_getcpu", "sched_getparam", "sched_getscheduler", "sched_priority",
        "sched_rr_get_interval", "sched_setaffinity", "sched_setparam",
        "sched_setscheduler", "sched_yield", "searchfs", "secure_getenv", "seed48",
        "seed48_r", "segsz_t", "set_constraint_handler_s", "setattrlist",
        "setattrlistat", "setbuffer", "setdomainname", "setgroups", "sethostid",
        "sethostname", "setiopolicy_np", "setkey", "setlinebuf", "setlogin",
        "setloginclass", "setmode", "setpriority", "setproctitle", "setproctitle_fast",
        "setprogname", "setregid", "setresgid", "setresuid", "setreuid", "setrgid",
        "setrlimit", "setruid", "setsgroups_np", "setstate", "setstate_r",
        "setusershell", "setwgroups_np", "sig_atomic_t", "sig_t", "siginfo_t",
        "sigjmp_buf", "siglongjmp", "sigmask", "signgam", "sigset_t", "sigsetjmp",
        "size_t", "snwprintf", "socklen_t", "speed_t", "sprintf_s", "sradixsort",
        "srand48", "srand48_r", "sranddev", "srandom_r", "srandomdev", "sscanf_s",
        "ssize_t", "stack_t", "stderr", "stdin", "stdout", "strcasecmp_l", "strcasestr",
        "strcat_s", "strchrnul", "strcmpi", "strcoll_l", "strcpy_s", "strerror_l",
        "strerror_r", "strerror_s", "strftime_l", "stricmp", "strlcat", "strlcpy",
        "strlwr", "strlwr_l", "strmode", "strncasecmp_l", "strncat_s", "strncpy_s",
        "strnicmp", "strnlen_s", "strnset", "strnstr", "strptime", "strrev", "strsep",
        "strset", "strsignal", "strsignal_r", "strtofflags", "strtok_s", "strtonum",
        "strtoq", "strtouq", "strupr", "strverscmp", "strxfrm_l", "suboptarg",
        "suseconds_t", "sv_onstack", "swab", "swapoff", "swapon", "swprintf",
        "swprintf_s", "swscanf", "swscanf_s", "sync_volume_np", "sys_errlist",
        "sys_nerr", "syscall", "syscall_arg_t", "syscallarg_t", "sysconf", "tcdrain",
        "tcflag_t", "tcflow", "tcflush", "tcgetattr", "tcgetpgrp", "tcgetsid",
        "tcgetwinsize", "tcsendbreak", "tcsetattr", "tcsetpgrp", "tcsetsid",
        "tcsetwinsize", "tempnam", "threadlocinfo", "time2posix", "time_t", "timegm",
        "timelocal", "timer_create", "timer_delete", "timer_getoverrun",
        "timer_gettime", "timer_oshandle_np", "timer_settime", "timer_t", "timerclear",
        "timercmp", "timerisset", "timespec_getres", "timezone", "timingsafe_bcmp",
        "timingsafe_memcmp", "tmpnam_r", "tmpnam_s", "ttyname", "ttyname_r", "ttyslot",
        "tzname", "tzset", "tzsetwall", "u_char", "u_int", "u_int16_t", "u_int32_t",
        "u_int64_t", "u_int8_t", "u_long", "u_quad_t", "u_register_t", "u_short",
        "ualarm", "ucontext_t", "uid_t", "uint", "uint16_t", "uint32_t", "uint64_t",
        "uint8_t", "uint_fast16_t", "uint_fast32_t", "uint_fast64_t", "uint_fast8_t",
        "uint_least16_t", "uint_least32_t", "uint_least64_t", "uint_least8_t",
        "uintmax_t", "uintptr_t", "ulltoa", "ulltow", "ulong", "ultoa", "undelete",
        "ungetwc", "unlikely", "unlockpt", "unwhiteout", "useconds_t", "user_addr_t",
        "user_long_t", "user_off_t", "user_size_t", "user_ssize_t", "user_time_t",
        "user_ulong_t", "ushort", "uuid_t", "va_arg", "va_copy", "va_end", "va_list",
        "va_start", "vasprintf", "vdprintf", "vfprintf_s", "vfwprintf", "vfwprintf_s",
        "vfwscanf", "vhangup", "vm_offset_t", "vm_ooffset_t", "vm_paddr_t",
        "vm_pindex_t", "vm_size_t", "vprintf_s", "vsnprintf_s", "vsnwprintf",
        "vsprintf_s", "vswprintf", "vswprintf_s", "vswscanf", "vwprintf", "vwprintf_s",
        "vwscanf", "w_coredump", "w_retcode", "w_stopsig", "w_stopval", "w_termsig",
        "wchar_t", "wcscat", "wcscat_s", "wcschr", "wcscmp", "wcscoll", "wcscpy",
        "wcscpy_s", "wcscspn", "wcsdup", "wcsftime", "wcsicmp", "wcsicoll", "wcslen",
        "wcslwr", "wcsncat", "wcsncat_s", "wcsncmp", "wcsncpy", "wcsncpy_s", "wcsnicmp",
        "wcsnlen", "wcsnlen_s", "wcsnset", "wcspbrk", "wcsrchr", "wcsrev", "wcsset",
        "wcsspn", "wcsstr", "wcstod", "wcstof", "wcstok", "wcstok_s", "wcstol",
        "wcstold", "wcstombs_s", "wcstoul", "wcsupr", "wcswcs", "wcsxfrm", "wctomb_s",
        "wctype_t", "wint_t", "wpopen", "wprintf", "wprintf_s", "wscanf", "wscanf_s",
        "wtoll",
        NULL
    };
    static const char** sorted = NULL;
    static size_t count = 0;
    if (!sorted) {
        size_t n = 0;
        while (reserved[n]) n++;
        const char** s = (const char**)malloc(n * sizeof(*s));
        if (!s) {
            for (size_t i = 0; i < n; i++)
                if (strcmp(name, reserved[i]) == 0) return 1;
            return c_math_function(name);
        }
        memcpy(s, reserved, n * sizeof(*s));
        qsort(s, n, sizeof(*s), cmp_c_name);
        count = n;
        sorted = s;
    }
    if (bsearch(&name, sorted, count, sizeof(*sorted), cmp_c_name)) return 1;
    return c_math_function(name);
}

// Mangle an Aether name to avoid C reserved word collision.
// Interned (#2539): one static buffer gave the second of two names in a
// single printf the first one's spelling.
/* #4274: a function of the program's own that module_name_own_builtins gave
 * another name in the tree, by that name, with the one it was written with:
 * its C name is still made from what was written, for a C host that calls it
 * and an object that exports it. Filled by note_written_c_names. */
static StrMap g_written_c_names;

const char* safe_c_name(const char* name) {
    if (!name) return name;
    const char* written = strmap_count(&g_written_c_names) > 0
                              ? (const char*)strmap_get(&g_written_c_names, name) : NULL;
    if (written) name = written;
    /* A keyword too: a function named `typeof` was emitted as one. */
    if (!is_c_reserved_word(name) && !is_c_keyword(name)) return name;
    return cg_internf("ae_%s", name);
}

// #976: is `name` a C reserved keyword (as opposed to a libc symbol)?
// These are the names that cannot be a C identifier AT ALL — a variable,
// parameter, or struct field spelled this way is a hard C syntax error, not
// a link-time collision. A perfectly ordinary Aether identifier (`short`,
// `long`, `char`, `default`) lands here and must be mangled in codegen so it
// still compiles. Includes C89/C99/C11 keywords plus the common
// header-provided keywords/macros (`bool`/`true`/`false` from <stdbool.h>,
// C23 spellings) that the generated prelude may pull in.
int is_c_keyword(const char* name) {
    if (!name) return 0;
    static const char* kw[] = {
        // C89
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "int", "long", "register", "return", "short", "signed", "sizeof",
        "static", "struct", "switch", "typedef", "union", "unsigned", "void",
        "volatile", "while",
        // C99 / C11
        "inline", "restrict",
        "_Alignas", "_Alignof", "_Atomic", "_Bool", "_Complex", "_Generic",
        "_Imaginary", "_Noreturn", "_Static_assert", "_Thread_local",
        // <stdbool.h> / C23 spellings that behave as keywords/macros
        "bool", "true", "false", "nullptr", "typeof", "typeof_unqual",
        "alignas", "alignof", "static_assert", "thread_local", "constexpr",
        // Macros a C compiler defines unasked in its GNU modes (gcc -dM -E):
        // `linux` and `unix` are 1 on Linux and the BSDs, `i386` on 32-bit
        // x86, so a variable called `linux` came out as `int 1 = ...`
        // ("expected identifier before numeric constant"). Only names a
        // target Aether builds for defines: a renamed local captured by a
        // quote is not yet found by its cell (the capture list keeps the
        // name as written), so renaming a name that worked would break it.
        "linux", "unix", "i386",
        NULL
    };
    for (int i = 0; kw[i]; i++) {
        if (strcmp(name, kw[i]) == 0) return 1;
    }
    return 0;
}

/* #1256 follow-up: names the Windows SDK claims at file scope. With module
 * consts lowered to real C identifiers (static const) instead of #defines,
 * a const named DOUBLE collides with windef.h's `typedef double DOUBLE` in
 * any generated TU that includes <windows.h>: "redeclared as a different
 * kind of symbol". TRUE/FALSE are macros there, which is worse: the
 * preprocessor rewrites the declaration itself. Mangled on every platform
 * so programs behave identically on POSIX and Windows. Curated to the
 * windef.h/winnt.h names plausible as user constants. */
static int is_winapi_reserved_name(const char* name) {
    if (!name) return 0;
    static const char* win[] = {
        "BOOL", "BOOLEAN", "BYTE", "CHAR", "DOUBLE", "DWORD", "DWORD64",
        "FLOAT", "HANDLE", "INT", "INT8", "INT16", "INT32", "INT64",
        "LONG", "LONG64", "LPSTR", "LPCSTR", "LPVOID", "PVOID", "SHORT",
        "SIZE_T", "SSIZE_T", "UCHAR", "UINT", "UINT8", "UINT16", "UINT32",
        "UINT64", "ULONG", "ULONG64", "USHORT", "VOID", "WCHAR", "WORD",
        "TRUE", "FALSE", "NULL", "IGNORE", "INFINITE", "ERROR", "OPTIONAL",
        NULL
    };
    for (int i = 0; win[i]; i++) {
        if (strcmp(name, win[i]) == 0) return 1;
    }
    return 0;
}

/* Object-like macros, and library objects reached through a macro, that the
 * headers every generated TU includes put at file scope. A local, parameter
 * or field spelled like one is rewritten by the preprocessor before the C
 * compiler sees it: `EOF = 1` becomes `(-1) = 1` everywhere, `errno = 5`
 * becomes an assignment to a function call, and under the Windows UCRT
 * `stdout = x` becomes `(__acrt_iob_func(1)) = x`. The program type-checked,
 * and the C compile fails with errors pointing into generated code. glibc
 * happens to define `stdout` as itself, so that one built on Linux and broke
 * only on Windows. Mangled on every platform, as the Windows SDK names are,
 * so a program behaves the same everywhere. Curated to the standard headers
 * the prelude includes -- <stdio.h>, <stdlib.h>, <stdint.h>, <time.h>, and
 * <errno.h> through the runtime headers -- plus `environ`, which the UCRT
 * defines as a macro. */
static int is_c_header_macro_name(const char* name) {
    if (!name) return 0;
    static const char* macros[] = {
        // <stdio.h>
        "stdin", "stdout", "stderr", "EOF", "BUFSIZ", "FILENAME_MAX",
        "FOPEN_MAX", "TMP_MAX", "L_tmpnam", "SEEK_SET", "SEEK_CUR", "SEEK_END",
        // <stdlib.h>
        "EXIT_SUCCESS", "EXIT_FAILURE", "RAND_MAX", "MB_CUR_MAX", "environ",
        // <errno.h>
        "errno",
        // <time.h>
        "CLOCKS_PER_SEC",
        // <stdint.h> limits
        "INT8_MIN", "INT8_MAX", "INT16_MIN", "INT16_MAX",
        "INT32_MIN", "INT32_MAX", "INT64_MIN", "INT64_MAX",
        "UINT8_MAX", "UINT16_MAX", "UINT32_MAX", "UINT64_MAX",
        "INTPTR_MIN", "INTPTR_MAX", "UINTPTR_MAX",
        "INTMAX_MIN", "INTMAX_MAX", "UINTMAX_MAX",
        "SIZE_MAX", "PTRDIFF_MIN", "PTRDIFF_MAX",
        NULL
    };
    for (int i = 0; macros[i]; i++) {
        if (strcmp(name, macros[i]) == 0) return 1;
    }
    /* #3806: the <stdatomic.h> names is_c_reserved_word lists. A local
     * spelled `memory_order_relaxed` shadowed the enum constant the
     * runtime's atomic macros pass, and one spelled `atomic_int` the type
     * they declare, so code after it in the same scope compiled against
     * the user's variable. */
    if ((strncmp(name, "atomic_", 7) == 0 || strncmp(name, "memory_order", 12) == 0 ||
         strcmp(name, "kill_dependency") == 0) &&
        is_c_reserved_word(name))
        return 1;
    return 0;
}

// #976: mangle a value/variable identifier that is a C keyword to a valid C
// identifier. Non-keywords pass through unchanged, so normal code is emitted
// verbatim and only the (previously broken) keyword names are rewritten. The
// `ae_` prefix matches safe_c_name's convention. Must be applied at EVERY
// site that emits this value's C name (declaration, reference, parameter,
// capture field, loop var, …) so the spelling stays consistent.
const char* safe_value_name(const char* name) {
    if (!name) return name;
    if (!is_c_keyword(name)) return name;
    return cg_internf("ae_%s", name);
}

/* Source position of the construct codegen is lowering right now.
 * get_c_type() and the other Type-only helpers have no AST node to blame,
 * so a diagnostic raised from inside them would print with no file or line
 * and be impossible to act on. generate_statement / generate_expression /
 * the function emitter keep this current as they walk. */
/* Copied, not borrowed: the names belong to AST nodes, and a caller that
 * frees a program and compiles another in the same process (the compiler's
 * own unit tests do exactly that) would otherwise leave these pointing into
 * freed memory, to be read by the next diagnostic. */
static char g_diag_file[512];
static int g_diag_line = 0;
static int g_diag_column = 0;
static char g_diag_func[160];
static char g_diag_context[192];

void codegen_note_diag_pos(const ASTNode* node) {
    if (!node || node->line <= 0) return;
    g_diag_line = node->line;
    g_diag_column = node->column;
    if (node->source_file) {
        snprintf(g_diag_file, sizeof(g_diag_file), "%s", node->source_file);
    }
}

void codegen_note_diag_func(const char* name) {
    if (name) {
        snprintf(g_diag_func, sizeof(g_diag_func), "%s", name);
    } else {
        g_diag_func[0] = '\0';
    }
}

/* NULL rather than "" when unset: the reporter prints the filename only when
 * it has one, and an empty string is not the same as absent. */
static const char* codegen_diag_file(void) {
    return g_diag_file[0] ? g_diag_file : NULL;
}

const char* codegen_diag_context(void) {
    if (!g_diag_func[0]) return NULL;
    snprintf(g_diag_context, sizeof(g_diag_context), "in function %s", g_diag_func);
    return g_diag_context;
}

const char* get_c_type(Type* type) {
    if (!type) {
        AetherError w = {NULL, NULL, 0, 0, "internal: NULL type in codegen, defaulting to int",
                         "this is a compiler bug, please report it", NULL, AETHER_ERR_NONE};
        aether_warning_report(&w);
        return "int";
    }

    /* C ABI scalar alias — emit the exact C spelling (size_t,
     * uint32_t, intptr_t, ...) so an Aether `extern` prototype matches
     * the system header. The alias's `kind` still drives everything
     * else; only the emitted name differs. */
    if (type->c_alias) {
        return type->c_alias;
    }

    switch (type->kind) {
        case TYPE_INT: return "int";
        case TYPE_INT64: return "int64_t";
        case TYPE_UINT64: return "uint64_t";
        case TYPE_UINT32: return "uint32_t";
        case TYPE_UINT16: return "uint16_t";
        case TYPE_UINT8: return "uint8_t";
        case TYPE_DURATION: return "int64_t";
        /* Aether `float` lowers to C `double`. The naming is legacy
         * (Aether predates having two FP types), but the storage and
         * ABI have always been 8-byte IEEE-754 — local variables are
         * stored as C-double via bare `1.0` literals (which are
         * C-double, not C-float), and extern function signatures
         * already emit `double` (see codegen_func.c:325). Struct
         * fields and forward declarations were the holdouts emitting
         * 4-byte C `float`, which created an ABI mismatch when an
         * Aether-defined function was called from C with a `double`
         * argument. Now consistent everywhere. */
        case TYPE_FLOAT: return "double";
        case TYPE_LONGDOUBLE: return "long double";
        case TYPE_FLOAT32: return "float";
        case TYPE_F32X4: return "AeF32x4";
        case TYPE_F64X2: return "AeF64x2";
        case TYPE_I32X4: return "AeI32x4";
        case TYPE_I64X2: return "AeI64x2";
        case TYPE_I16X8: return "AeI16x8";
        case TYPE_F32X8: return "AeF32x8";
        case TYPE_I32X8: return "AeI32x8";
        case TYPE_F64X4: return "AeF64x4";
        case TYPE_I64X4: return "AeI64x4";
        case TYPE_BOOL: return "int";
        /* `unsigned char` (not `uint8_t`) so the compiler's strict-aliasing
         * exemption applies: code may legally read or write any other
         * type's bytes through an `unsigned char *`. uint8_t is a typedef
         * of `unsigned char` on most platforms but the C standard does
         * not require it; using uint8_t* to scrape bytes from another
         * type's storage is technically a strict-aliasing violation.
         * `unsigned char` is the right C type for "the octet at this
         * address" semantics — which is exactly what `byte` means. */
        case TYPE_BYTE: return "unsigned char";
        case TYPE_STRING: return "const char*";
        case TYPE_VOID: return "void";
        case TYPE_ACTOR_REF: {
            /* Interned (#2539): the four rotating 256-byte buffers these
             * cases used cut a long name, and a fifth call overwrote a
             * result a caller still held. */
            if (type->element_type && type->element_type->kind == TYPE_STRUCT && type->element_type->struct_name) {
                /* `actor_ref[P]`, P a protocol (#385): any actor that
                 * implements P, so no one actor's type. */
                if (aether_protocol_lookup(type->element_type->struct_name)) return "void*";
                return cg_internf("%s*", type->element_type->struct_name);
            }
            return "void*";
        }
        case TYPE_MESSAGE: return "Message";
        case TYPE_PTR: {
            /* `*StructName` (TYPE_PTR with a TYPE_STRUCT element) renders
             * as `StructName*` so the C type carries the struct identity
             * across declarations / parameters / returns. Bare `ptr` (no
             * element type) stays `void*`. Mirrors the TYPE_ACTOR_REF
             * shape just below.
             *
             * For `@c_import` structs we emit `struct Name*` instead:
             * aetherc doesn't synthesise a `typedef struct Name Name;`
             * for those (the header is supposed to), but some POSIX
             * headers (notably <time.h> with `struct tm`) don't ship
             * the convenience typedef.  `struct Name*` is universally
             * portable. */
            if (type->element_type && type->element_type->kind == TYPE_STRUCT &&
                type->element_type->struct_name) {
                const char* sname = type->element_type->struct_name;
                if (aether_is_c_struct_overlay(sname)) {
                    /* #891: a @c_struct overlay pointer is just a raw `void*`
                     * in the emitted C — there is no C struct type. Field
                     * access lowers to mem accessors at offsets. */
                    return "void*";
                } else if (aether_is_c_import_struct(sname)) {
                    return cg_internf("%s %s*", aether_c_tag(sname), sname);
                }
                return cg_internf("%s*", sname);
            }
            return "void*";
        }
        case TYPE_STRUCT: {
            const char* sname = type->struct_name ? type->struct_name : "unnamed";
            if (type->struct_name && aether_is_c_import_struct(type->struct_name)) {
                return cg_internf("%s %s", aether_c_tag(sname), sname);
            }
            return cg_intern(sname);
        }
        case TYPE_SUM:
            // #914: a sum type lowers to `typedef struct Name { Name_tag tag;
            // union {...} data; } Name;` (emitted by emit_sum_typedefs), so the
            // C type is just the sum's name.
            return cg_intern(type->struct_name ? type->struct_name : "_sum");
        case TYPE_ENUM:
            // #1044: an enum lowers to `typedef enum { Name_Member = v, ... }
            // Name;` (emitted by emit_enum_typedef), so the C type is the name.
            return cg_intern(type->struct_name ? type->struct_name : "_enum");
        case TYPE_ISOLATED:
            /* #479: Isolated[T] is a compile-time-only, move-only wrapper. It
             * lowers to the C type of the wrapped T with zero runtime cost
             * (mirrors distinct types); isolate()/consume() are no-ops. */
            return type->element_type ? get_c_type(type->element_type) : "void*";
        case TYPE_BITSET:
            /* #1046: bit_set[E] is a set of enum members backed by an unsigned
             * 64-bit word (one bit per member, at the member's enum value).
             * Set operations lower to bitwise ops; zero runtime cost. */
            return "unsigned long long";
        case TYPE_BITSTRUCT:
            /* #1132: a bitstruct IS its backing integer — there is no C struct
             * and, deliberately, no C bitfield (whose signedness and layout are
             * implementation-defined). Field access lowers to shift/mask against
             * this word, so the layout is exact and portable. */
            return type->element_type ? get_c_type(type->element_type)
                                      : "unsigned char";
        case TYPE_ARRAY:
            if (type->array_size > 0) {
                return cg_internf("%s[%d]", get_c_type(type->element_type), type->array_size);
            }
            /* #1286: an unsized `T[]` is a slice, `{ ptr, len }`. */
            return "AetherSlice";
        case TYPE_TUPLE: {
            /* `_tuple` and each element's C type, identifier-sanitised. The
             * whole name (#2539): cut at 240 bytes, two tuples that differed
             * past it shared one typedef. */
            size_t cap = 64, pos = 0;
            char* buffer = (char*)aether_xrealloc(NULL, cap);
            pos = (size_t)snprintf(buffer, cap, "_tuple");
            for (int i = 0; i < type->tuple_count; i++) {
                const char* elem = get_c_type(type->tuple_types[i]);
                // Sanitize: "const char*" -> "string", "void*" -> "ptr",
                // and the space-containing spellings that would otherwise
                // produce an invalid identifier (#1033: byte tuple fields).
                if (strcmp(elem, "const char*") == 0) elem = "string";
                else if (strcmp(elem, "void*") == 0) elem = "ptr";
                else if (strcmp(elem, "unsigned char") == 0) elem = "byte";
                else if (strcmp(elem, "long double") == 0) elem = "longdouble";
                size_t need = pos + 1 + strlen(elem) + 1;
                if (need > cap) {
                    while (cap < need) cap *= 2;
                    buffer = (char*)aether_xrealloc(buffer, cap);
                }
                // Any remaining non-identifier character (the `*` in a
                // struct-pointer element like `Node*`, or an embedded space)
                // would make an invalid C typedef name; map it to '_', the
                // same sanitization the optional-type namer below applies.
                buffer[pos++] = '_';
                for (const char* e = elem; *e; e++) {
                    char c = *e;
                    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '_';
                    buffer[pos++] = ok ? c : '_';
                }
                buffer[pos] = '\0';
            }
            const char* name = cg_intern_n(buffer, pos);
            free(buffer);
            return name;
        }
        case TYPE_OPTIONAL: {
            // #340: `T?` lowers to a per-T tagged struct `ae_opt_<T>`
            // (`{ bool has; T val; }`), emitted on first use by
            // ensure_optional_typedef. The mangled name uses the inner C
            // type, identifier-sanitised (string/ptr aliases, non-alnum -> _).
            const char* inner = type->element_type ? get_c_type(type->element_type) : "int";
            if (strcmp(inner, "const char*") == 0) inner = "string";
            else if (strcmp(inner, "void*") == 0) inner = "ptr";
            size_t n = strlen(inner);
            char* safe = (char*)aether_xrealloc(NULL, 7 + n + 1);
            memcpy(safe, "ae_opt_", 7);
            for (size_t i = 0; i < n; i++) {
                char c = inner[i];
                int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_';
                safe[7 + i] = ok ? c : '_';
            }
            const char* name = cg_intern_n(safe, 7 + n);
            free(safe);
            return name;
        }
        case TYPE_FUNCTION:
            /* Typed C function pointer (storage = void*).  The call
             * site injects a `((R (*)(T1, T2))(v))` cast — keeping the
             * storage as void* avoids C-side typedef synthesis and
             * keeps the FFI path uniform across all signatures. */
            if (type->is_fnptr) return "void*";
            return "_AeClosure";
        case TYPE_UNKNOWN: {
            AetherError w = {codegen_diag_file(), NULL, g_diag_line, g_diag_column,
                             "unresolved type in codegen, defaulting to int",
                             "add explicit type annotation or check that the variable is initialized",
                             codegen_diag_context(), AETHER_ERR_NONE};
            aether_warning_report(&w);
            return "int";
        }
        default: {
            const char* wbuf = "";
            wbuf = aether_internf("internal: unknown type kind %d in codegen, defaulting to void", type->kind);
            AetherError w = {codegen_diag_file(), NULL, g_diag_line, g_diag_column, wbuf,
                             "this is a compiler bug, please report it",
                             codegen_diag_context(), AETHER_ERR_NONE};
            aether_warning_report(&w);
            return "void";
        }
    }
}

// Map an Aether type to the stable public ABI type used in aether_<name>
// alias stubs emitted by --emit=lib. This is a *public contract* — language
// bindings (Java Panama, Python ctypes, SWIG) see these signatures.
//
// Returns NULL if the type cannot be represented across the FFI boundary
// in v1 (e.g. tuples, structs, closures). Callers should skip emitting
// an alias for that function and emit a diagnostic instead.
//
// Type mapping:
//   int     -> int32_t         (fixed width for cross-language clarity)
//   int64   -> int64_t
//   uint64  -> uint64_t
//   float   -> float           (IEEE 754 binary32, matches C float)
//   bool    -> int32_t         (0/1)
//   string  -> const char*
//   ptr     -> AetherValue*    (opaque handle; see runtime/aether_config.h)
//   void    -> void            (return type only; rejected as a parameter)
//
// AetherValue* is a forward-declared opaque type in aether_config.h that
// wraps whatever internal representation Aether uses for maps/lists/ptrs.
static const char* get_abi_type(Type* type) {
    if (!type) return NULL;
    if (type->c_alias) return type->c_alias;
    switch (type->kind) {
        case TYPE_INT:    return "int32_t";
        case TYPE_INT64:  return "int64_t";
        case TYPE_UINT64: return "uint64_t";
        case TYPE_UINT32: return "uint32_t";
        case TYPE_UINT16: return "uint16_t";
        case TYPE_UINT8:  return "uint8_t";
        case TYPE_DURATION: return "int64_t";
        /* Aether `float` is C `double` (8 bytes, binary64) — see
         * get_c_type() for rationale. The public ABI (`aether_*`
         * wrapper symbols emitted with --emit=lib) follows suit. */
        case TYPE_FLOAT:  return "double";
        case TYPE_LONGDOUBLE: return "long double";
        case TYPE_FLOAT32: return "float";
        /* #2146: a lane type crosses the public ABI as the same vector type
         * the generated C uses; a consumer includes the emitted header. */
        case TYPE_F32X4: return "AeF32x4";
        case TYPE_F64X2: return "AeF64x2";
        case TYPE_I32X4: return "AeI32x4";
        case TYPE_I64X2: return "AeI64x2";
        case TYPE_I16X8: return "AeI16x8";
        case TYPE_F32X8: return "AeF32x8";
        case TYPE_I32X8: return "AeI32x8";
        case TYPE_F64X4: return "AeF64x4";
        case TYPE_I64X4: return "AeI64x4";
        case TYPE_BOOL:   return "int32_t";
        case TYPE_BYTE:   return "unsigned char";
        case TYPE_STRING: return "const char*";
        case TYPE_VOID:   return "void";
        case TYPE_PTR:    return "AetherValue*";
        /* #2297: a C function pointer (`fn(A) -> R`) is `void*` storage in
         * the generated C, so it crosses as one. A closure (bare `fn`) is an
         * _AeClosure {fn, env}, which every Aether image declares the same
         * way, so it crosses by value to an Aether importer; like a struct
         * by value, it stays out of the C header (abi_is_struct_value). */
        case TYPE_FUNCTION: return type->is_fnptr ? "void*" : "_AeClosure";
        /* #2297: a struct crosses BY VALUE under its own name. An Aether
         * importer re-declares it from the catalog's struct records (same
         * fields, same codegen, so the same C layout); a C consumer of an
         * --emit=csrc header does not get the layout, so those prototypes
         * are left out of the header (emit_lib_alias_stubs). */
        case TYPE_STRUCT: return type->struct_name;
        /* #3808: these crossed as the int32_t a NULL fell back to, which a
         * C enum is and the others are not: a bit set is a 64-bit word and
         * was cut to 32 bits, a bitstruct is its backing word. */
        case TYPE_ENUM:   return "int32_t";
        case TYPE_BITSET: return "uint64_t";
        case TYPE_BITSTRUCT: return get_abi_type(type->element_type);
        default:          return NULL;
    }
}

/* #4100: a tuple result crosses as its `_tuple_...` struct, by value,
 * when every element would cross on its own; a slice parameter as the
 * AetherSlice itself, which an Aether importer's `@aether T[]` passes, and
 * a slice result too (#4158), which its `-> T[] @aether` takes. Only an
 * Aether importer declares either (abi_is_struct_value). */
static int abi_fixed_array_crosses(Type* t);

static int abi_tuple_crosses(Type* t) {
    if (!t || t->c_alias || t->kind != TYPE_TUPLE || t->tuple_count <= 0) return 0;
    for (int i = 0; i < t->tuple_count; i++) {
        Type* e = t->tuple_types[i];
        if (abi_fixed_array_crosses(e)) continue;   /* #4258 */
        const char* abi = e && !type_is_slice(e) && e->kind != TYPE_TUPLE ? get_abi_type(e) : NULL;
        if (!abi || strcmp(abi, "void") == 0) return 0;
    }
    return 1;
}

static int abi_slice_crosses(Type* t) {
    if (!t || t->c_alias || !type_is_slice(t) || !t->element_type) return 0;
    Type* e = t->element_type;
    const char* abi = !type_is_slice(e) && e->kind != TYPE_TUPLE ? get_abi_type(e) : NULL;
    return abi && strcmp(abi, "void") != 0;
}

static const char* cg_type_source(const Type* t);

/* #4247: a fixed array parameter (`at: float[4]`) crosses as every C array
 * parameter does, by a pointer to the caller's elements: the generated
 * function takes it that way and copies the elements on entry, so the
 * library's writes stay its own. #4258: a result crosses in the struct the
 * generated function returns it in (c_result_type). Its elements cross when
 * each would on its own. */
static int abi_fixed_array_crosses(Type* t) {
    if (!t || t->c_alias || t->kind != TYPE_ARRAY || t->array_size <= 0 || !t->element_type) return 0;
    Type* e = t->element_type;
    const char* abi = e->kind != TYPE_ARRAY && e->kind != TYPE_TUPLE ? get_abi_type(e) : NULL;
    return abi && strcmp(abi, "void") != 0 && cg_type_source(t) != NULL;
}

/* #2297: does `t` cross the lib ABI as a by-value struct? A closure is
 * one too: an _AeClosure, whose layout and calling convention only an
 * Aether importer knows; and so are a tuple and a slice (#4100), and a
 * fixed array of any of these (#4247). */
static int abi_is_struct_value(Type* t) {
    if (abi_fixed_array_crosses(t)) return abi_is_struct_value(t->element_type);
    if (t && !t->c_alias && t->kind == TYPE_FUNCTION && !t->is_fnptr) return 1;
    if (abi_tuple_crosses(t) || abi_slice_crosses(t)) return 1;
    return t && !t->c_alias && t->kind == TYPE_STRUCT && t->struct_name;
}

/* #2665: is `fn` the definition a --emit=lib export is made from? A
 * function written as several clauses is one export, made from its first
 * clause; every other definition is one of its own. A legacy `export`
 * wraps none of them by now: the entry file's wrappers come off before the
 * checker runs (module_unwrap_entry_exports, #2699) and a module's at the
 * merge. */
static int lib_fn_is_export_head(ASTNode* program, ASTNode* fn) {
    ASTNode* first = find_function_definition_by_name(program, fn->value);
    return !first || first == fn;
}

/* #2665: the public C signature of the export `fn`. A function written as
 * several clauses has its set's: a parameter per position, of the type its
 * clauses give the position (fn_param_type_at), and the set's result
 * (fn_result_type). The gate read the first clause's own parameters, so a
 * literal pattern there (`fact(0)`) cost the set its alias while the
 * catalog, which read every clause, still named it.
 *
 * One entry per position, however many (#3574): 32 slots cost an export of
 * more parameters its alias, with a warning that a parameter type is not
 * representable, and named its parameters past the 32nd `argN` in the
 * catalog. lib_fn_signature allocates them; lib_sig_free gives them back. */
typedef struct {
    int count;
    Type** ptypes;
    const char** types;   /* the ABI spelling; a fixed array's is its element's */
    const char** names;
    const char** casts;   /* the real `Struct*` a typed pointer is cast to, or NULL */
    Type* result;         /* NULL: returns nothing */
} LibSig;

static void lib_sig_free(LibSig* sig) {
    free(sig->ptypes);
    free(sig->types);
    free(sig->names);
    free(sig->casts);
    sig->ptypes = NULL;
    sig->types = sig->names = sig->casts = NULL;
}

/* The name position `pos` of `fn` goes by: the first clause's that binds
 * one there, unless an earlier position took it, else `argN`. Names of the
 * positions before `pos` are in `sig`. */
static const char* lib_param_name(CodeGenerator* gen, ASTNode* fn, int pos, const LibSig* sig) {
    const DefClauses* dc = fn_def_clause_set(gen->program, fn);
    int n = dc ? dc->count : 1;
    for (int c = 0; c < n; c++) {
        ASTNode* p = fn_param_at(dc ? dc->nodes[c] : fn, pos);
        if (!p || !p->value ||
            (p->type != AST_PATTERN_VARIABLE && p->type != AST_VARIABLE_DECLARATION)) continue;
        int taken = 0;
        for (int k = 0; k < pos && !taken; k++) taken = strcmp(sig->names[k], p->value) == 0;
        if (!taken) return p->value;
    }
    return cg_internf("arg%d", pos);
}

/* Fills `sig` for `fn`. Returns 1 when the export has an alias: every
 * position takes one value of a type the ABI represents (a list pattern
 * takes a pointer and a length) and the result is no tuple; otherwise 0,
 * with `*why` "param" or "tuple". */
static int lib_fn_signature(CodeGenerator* gen, ASTNode* fn, LibSig* sig, const char** why) {
    const DefClauses* dc = fn_def_clause_set(gen->program, fn);
    int nclauses = dc ? dc->count : 1;
    sig->count = 0;
    sig->result = fn_result_type(gen, fn);
    int npos = fn_param_count(fn);
    size_t slots = (size_t)(npos > 0 ? npos : 1);
    sig->ptypes = (Type**)calloc(slots, sizeof(Type*));
    sig->types = (const char**)calloc(slots, sizeof(char*));
    sig->names = (const char**)calloc(slots, sizeof(char*));
    sig->casts = (const char**)calloc(slots, sizeof(char*));
    if (!sig->ptypes || !sig->types || !sig->names || !sig->casts) {
        fprintf(stderr, "aetherc: out of memory reading an export's signature\n");
        exit(1);
    }
    /* Every position's name first: the catalog's records name a parameter
     * whether or not the export has an alias. */
    for (int pos = 0; pos < npos; pos++)
        sig->names[pos] = lib_param_name(gen, fn, pos, sig);
    for (int pos = 0; pos < npos; pos++) {
        int list = 0;
        for (int c = 0; c < nclauses && !list; c++) {
            ASTNode* p = fn_param_at(dc ? dc->nodes[c] : fn, pos);
            list = p && (p->type == AST_PATTERN_LIST || p->type == AST_PATTERN_CONS);
        }
        Type* t = fn_param_type_at(gen, fn, pos);
        const char* abi = abi_slice_crosses(t) ? "AetherSlice"
                          : abi_fixed_array_crosses(t) ? get_abi_type(t->element_type)
                                                       : get_abi_type(t);
        if (list || !abi || strcmp(abi, "void") == 0) {
            *why = "param";
            return 0;
        }
        sig->ptypes[pos] = t;
        sig->types[pos] = abi;
        /* Typed struct pointer: ABI is AetherValue*, real is Struct*. */
        sig->casts[pos] = (t->kind == TYPE_PTR && t->element_type &&
                           t->element_type->kind == TYPE_STRUCT) ? get_c_type(t) : NULL;
        sig->count++;
    }
    if (sig->result && sig->result->kind == TYPE_TUPLE && !abi_tuple_crosses(sig->result)) {
        *why = "tuple";
        return 0;
    }
    /* #3808: a result of a type the ABI does not carry (an optional, a
     * sum, an actor reference) is refused as a parameter of one is. A
     * slice crosses as the AetherSlice (#4158). Decided here, so the alias,
     * the catalog's record of it and the function's linkage
     * (lib_fn_is_local) agree: decided in the alias
     * emitter alone, the catalog advertised a c_symbol that did not exist.
     * An untyped result keeps the int32_t fallback. */
    if (sig->result && sig->result->kind != TYPE_UNKNOWN && sig->result->kind != TYPE_VOID &&
        sig->result->kind != TYPE_TUPLE && !abi_slice_crosses(sig->result) &&
        !abi_fixed_array_crosses(sig->result) && !get_abi_type(sig->result)) {
        *why = "result";
        return 0;
    }
    return 1;
}

/* ---- #2297: a package built as one library (--lib-package) ----
 *
 * The functions of the package's modules arrive merged under the
 * compiler's namespace prefix (`core_model_new`), which depends on which
 * other modules a compile loads, so it cannot be the library's ABI. Each
 * exported one gets a stable wrapper named after its module instead:
 * `aether_<module, dots as _>__<name>` (`aether_ae3d_core__model_new`),
 * and a catalog record giving the module it belongs to. The merged function
 * itself stays static; the wrapper is the export. */

/* `value` without its module's namespace prefix. */
static const char* lib_pkg_base_name(AetherModule* m, const char* value) {
    const char* ns = m->ns ? m->ns : module_namespace_of(m->name);
    size_t n = ns ? strlen(ns) : 0;
    if (n && strncmp(value, ns, n) == 0 && value[n] == '_') return value + n + 1;
    return value;
}

/* Interned and whole (#2539): a cut symbol named a wrapper that does not
 * exist, or made two exports with a long shared prefix one symbol. */
static const char* lib_pkg_symbol(AetherModule* m, const char* base) {
    size_t pre = strlen("aether_");
    size_t mlen = strlen(m->name);
    size_t blen = strlen(base);
    size_t n = pre + mlen + 2 + blen;
    char* out = (char*)aether_xrealloc(NULL, n + 1);
    memcpy(out, "aether_", pre);
    for (size_t i = 0; i < mlen; i++) out[pre + i] = m->name[i] == '.' ? '_' : m->name[i];
    out[pre + mlen] = '_';
    out[pre + mlen + 1] = '_';
    memcpy(out + pre + mlen + 2, base, blen);
    const char* r = cg_intern_n(out, n);
    free(out);
    return r;
}

/* Does the module make `base` public: its `exports (...)` list names it, or
 * it has no list; a trailing `_` is always private (#279). */
static int lib_pkg_exports(AetherModule* m, const char* base) {
    size_t n = strlen(base);
    if (n == 0 || base[n - 1] == '_') return 0;
    if (m->export_count == 0 || module_is_exported(m, base)) return 1;
    if (!module_exports_symbol(m, base)) return 0;
    /* Listed only as `<leaf>_<base>`, which a caller may also write
     * `leaf.base`. When the module defines that longer name as a function
     * of its own, `base` is another function, unlisted and so private:
     * Ae3D's engine lists `engine_motion_blur_share`, a wrapper of its
     * private `motion_blur_share`, and exporting both made the importer's
     * stub fail with E0305 (two names for `engine.motion_blur_share`). */
    const char* leaf = module_last_segment(m->name);
    size_t ln = strlen(leaf) + 1 + n + 1;
    char* longer = (char*)aether_xrealloc(NULL, ln);
    snprintf(longer, ln, "%s_%s", leaf, base);
    int other = module_defines_function_named(m, longer);
    free(longer);
    return !other;
}

/* The public identity of a top-level function in a --emit=lib build, or 0
 * when it is not part of the library's surface. `*alias` receives the
 * wrapper symbol (interned), `*name` the name the catalog gives it,
 * `*module` the package module it belongs to ("" for the entry's own
 * functions). */
static int lib_fn_identity(ASTNode* fn, const char** alias,
                           const char** name, const char** module) {
    if (fn->is_imported) {
        AetherModule* m = module_lib_package_module_of(fn);
        if (!m) return 0;
        const char* base = lib_pkg_base_name(m, fn->value);
        if (!lib_pkg_exports(m, base)) return 0;
        *alias = lib_pkg_symbol(m, base);
        *name = base;
        *module = m->name;
        return 1;
    }
    const char* written = ast_written_name(fn);
    size_t name_len = strlen(written);
    if (name_len > 0 && written[name_len - 1] == '_') return 0;
    /* `aether_<name>`, but where that is a function of the runtime's, which
     * the library's would replace or not compile beside. */
    static const char* const runtime_names[] = {
        "clock_ns", "convert_type", "is_type", "sandbox_pop", "sandbox_push",
        "spawn_sandboxed", "string_length", "typeof", NULL
    };
    int runtimes = 0;
    for (int i = 0; runtime_names[i] && strcmp(written, fn->value) != 0; i++)
        if (strcmp(written, runtime_names[i]) == 0) runtimes = 1;
    *alias = cg_internf(runtimes ? "aether_ae_%s" : "aether_%s", written);
    *name = written;
    *module = "";
    return 1;
}

/* Schema 1.13: the catalog name of the factory a `builder ... with <factory>`
 * makes its config with, NULL for a builder of the default `map_new`. The
 * factory of a library export is named as the catalog names that export (its
 * bare name, of the builder's own module in a package; `<module>.<name>` for
 * another module's); any other function is named by its name in its own
 * source. An importer that finds no such export of the builder's module
 * leaves the builder out of its interface, with a warning. */
static const char* lib_builder_factory(CodeGenerator* gen, ASTNode* builder) {
    if (!builder || builder->type != AST_BUILDER_FUNCTION || !builder->annotation ||
        !builder->annotation[0])
        return NULL;
    ASTNode* def = gen->program
                   ? find_function_definition_by_name(gen->program, builder->annotation) : NULL;
    if (def && def->type == AST_FUNCTION_DEFINITION) {
        const char* alias = NULL;
        const char* name = NULL;
        const char* module = "";
        AetherModule* bm = builder->is_imported ? module_lib_package_module_of(builder) : NULL;
        const char* own = bm ? bm->name : "";
        if (lib_fn_identity(def, &alias, &name, &module))
            return strcmp(module, own) == 0 ? name : cg_internf("%s.%s", module, name);
        AetherModule* pm = def->is_imported ? module_lib_package_module_of(def) : NULL;
        if (pm) return lib_pkg_base_name(pm, def->value);
    }
    return builder->annotation;
}

/* #2937: a library function whose `aether_<name>` alias is its export keeps
 * its own name inside the library (AETHER_LIB_LOCAL): on ELF a call through
 * an exported name binds to the first definition in the process, so a host
 * function of the same name took over the library's own calls. */
int lib_fn_is_local(CodeGenerator* gen, ASTNode* fn) {
    /* --emit=obj with --export: an exported function is the object's
     * interface, external with default visibility, and the rest are static
     * (fn_has_internal_linkage): nothing is a hidden external. */
    if (codegen_obj_scope()) return 0;
    if (!gen->emit_lib || !fn || fn->type != AST_FUNCTION_DEFINITION || !fn->value ||
        fn_has_internal_linkage(fn) || !gen->program) return 0;
    const char* alias;
    const char* name;
    const char* module;
    if (!lib_fn_identity(fn, &alias, &name, &module) || !lib_fn_is_export_head(gen->program, fn))
        return 0;
    LibSig sig;
    const char* why = NULL;
    int ok = lib_fn_signature(gen, fn, &sig, &why);
    lib_sig_free(&sig);
    return ok;
}

/* The public identity of a module-level const in a --emit=lib build. A
 * const merged in from an imported module is part of the surface only when
 * that module belongs to the package (#2297): such consts are not flagged
 * is_imported, so the originating file decides. `entry_gate` reports
 * whether the entry module's own exports list still has to be consulted. */
static int lib_const_identity(ASTNode* cd, const char** name, const char** module,
                              int* entry_gate) {
    const char* pub = const_public_name(cd);
    AetherModule* m = cd->source_file ? module_find_by_file(cd->source_file) : NULL;
    if (!m) {
        *name = pub;
        *module = "";
        *entry_gate = 1;
        return 1;
    }
    if (!module_in_lib_package(m)) return 0;
    const char* base = lib_pkg_base_name(m, pub);
    if (!lib_pkg_exports(m, base)) return 0;
    *name = base;
    *module = m->name;
    *entry_gate = 0;
    return 1;
}

// Emit `aether_<name>` alias stubs after normal top-level function emission.
// Called from generate_program only when --emit=lib or --emit=both is set.
//
// For each top-level AST_FUNCTION_DEFINITION whose parameter and return types
// are all representable in the public ABI, emit a wrapper:
//
//   int32_t aether_sum(int32_t a, int32_t b) { return sum(a, b); }
//
// Functions with unsupported types (tuples, structs, closures) are skipped
// with a compile-time warning so the user knows the function won't be
// exposed across the FFI boundary.
/* aether_<library id>_<suffix>: the library's own name for a function an
 * importer binds. Named for the library (the name it is given, else its
 * package, else its entry file's stem, so every target's build agrees),
 * and recorded in the catalog, so an importer never derives it. */
static const char* lib_symbol_for(const char* lib_id, const char* package,
                                  const char* source_file, const char* suffix) {
    const char* base = lib_id ? lib_id : package;
    const char* end = NULL;
    if (!base) {
        base = source_file ? source_file : "lib";
        for (const char* p = base; *p; p++)
            if (*p == '/' || *p == '\\') base = p + 1;
        end = strrchr(base, '.');
    }
    if (!end) end = base + strlen(base);
    /* The whole id (#3574): 128 bytes cut a long one, so two libraries
     * whose ids share their first 127 characters defined one symbol. */
    size_t n = (size_t)(end - base);
    char* id = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i < n; i++)
        id[i] = isalnum((unsigned char)base[i]) ? base[i] : '_';
    id[n] = '\0';
    const char* sym = cg_internf("aether_%s_%s", n ? id : "lib", suffix);
    free(id);
    return sym;
}

/* #2931: the function a caller gives a string an export returned back to,
 * so the library's own runtime, which made it, releases it. */
const char* lib_string_release_symbol_for(const char* lib_id, const char* package,
                                          const char* source_file) {
    return lib_symbol_for(lib_id, package, source_file, "string_release");
}

/* #2956: how the library's last call on this thread ended, read by an
 * Aether importer after each call (the library may run on a runtime of its
 * own, whose outcome the importer's aether_last_outcome cannot see), with
 * <symbol>_text for the reason. */
static const char* lib_outcome_symbol(CodeGenerator* gen) {
    return lib_symbol_for(gen->lib_id, module_lib_package(), gen->source_file, "outcome");
}

static const char* lib_string_release_symbol(CodeGenerator* gen) {
    return lib_string_release_symbol_for(gen->lib_id, module_lib_package(), gen->source_file);
}

/* #2956: an export that can neither panic, allocate, loop nor call anything
 * needs no execution frame: nothing can end it from outside its code, and
 * it changes nothing a frame gives back. Its stub calls it and records the
 * OK outcome (one runtime call) instead of saving the context for a panic
 * (about 5 ns a call on Windows MinGW). Kept narrow on purpose: scalar
 * locals and parameters, literals, + - * and comparisons (division can
 * trap), `!` and unary `-`, if/else, declarations, assignments to a local
 * and return. Anything else, and any doubt, gets the frame. */
static int lib_scalar_type(const Type* t) {
    if (!t) return 1;
    switch (t->kind) {
    case TYPE_INT: case TYPE_INT64: case TYPE_UINT64: case TYPE_UINT32: case TYPE_UINT16:
    case TYPE_UINT8: case TYPE_FLOAT: case TYPE_FLOAT32: case TYPE_BOOL: case TYPE_BYTE:
    case TYPE_VOID:
        return 1;
    default:
        return 0;
    }
}

static int lib_node_cannot_fail(const ASTNode* n) {
    if (!n) return 1;
    switch (n->type) {
    case AST_BLOCK: case AST_RETURN_STATEMENT: case AST_IF_STATEMENT:
    case AST_IF_EXPRESSION: case AST_EXPRESSION_STATEMENT: case AST_VARIABLE_DECLARATION:
    case AST_IDENTIFIER: case AST_LITERAL:
        break;
    case AST_ASSIGNMENT:
        if (n->child_count < 1 || !n->children[0] || n->children[0]->type != AST_IDENTIFIER) return 0;
        break;
    case AST_UNARY_EXPRESSION:
        if (!n->value || (strcmp(n->value, "-") != 0 && strcmp(n->value, "!") != 0)) return 0;
        break;
    case AST_BINARY_EXPRESSION: {
        static const char* const ok_ops[] = { "+", "-", "*", "<", ">", "<=", ">=", "==", "!=",
                                              "&&", "||" };
        int ok = 0;
        for (size_t k = 0; n->value && k < sizeof(ok_ops) / sizeof(ok_ops[0]); k++)
            if (strcmp(n->value, ok_ops[k]) == 0) ok = 1;
        if (!ok) return 0;
        break;
    }
    default:
        return 0;
    }
    if (!lib_scalar_type(n->node_type)) return 0;
    for (int i = 0; i < n->child_count; i++)
        if (!lib_node_cannot_fail(n->children[i])) return 0;
    return 1;
}

static int lib_export_frameless(CodeGenerator* gen, ASTNode* program, ASTNode* fn, const Type* result) {
    if (fn_c_callback_def(gen, fn)) return 0;
    if (!lib_scalar_type(result)) return 0;
    /* A clause set's members dispatch through generated code: framed. */
    int same_name = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (c && c->type == AST_EXPORT_STATEMENT && c->child_count > 0) c = c->children[0];
        if (c && c->type == AST_FUNCTION_DEFINITION && c->value && strcmp(c->value, fn->value) == 0)
            same_name++;
    }
    if (same_name != 1) return 0;
    ASTNode* body = NULL;
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode* c = fn->children[i];
        if (!c) continue;
        if (c->type == AST_VARIABLE_DECLARATION || c->type == AST_PATTERN_VARIABLE) {
            /* A named parameter; a literal or struct pattern makes a clause. */
            if (!lib_scalar_type(c->node_type)) return 0;
        } else if (c->type == AST_BLOCK && i == fn->child_count - 1) {
            body = c;
        } else {
            return 0;   /* guards, contracts, pattern parameters */
        }
    }
    return body && lib_node_cannot_fail(body);
}

/* #3388: the end of a stub whose function returned. A call can still have
 * failed: a stop noted after its last safe point (an allocation that failed
 * and that the code survived, the deadline's flag, a JSON parse that
 * stopped) gives it an outcome other than AETHER_OK at the leave. Such a
 * call returns its zero value, as every failed call does (libaether.h), so
 * what it would have returned is released here: the string's reference the
 * caller would have had, an owning struct's or closure's parts, a string
 * sequence. A `ptr` or a `*Struct` owns nothing (R4): what it points to is
 * not reached, as on a panic. `RET` is the stub's ABI spelling of `result`. */
static void emit_lib_stub_return(CodeGenerator* gen, Type* result, const char* ret_abi) {
    FILE* o = gen->output;
    fprintf(o, "    if (aether_exec_leave_outcome() != 0) {\n");
    if (result && !result->c_alias && result->kind == TYPE_STRING) {
        fprintf(o, "        string_release((const char*)_aether_r);\n");
    } else if (result && !result->c_alias && result->kind == TYPE_PTR) {
        if (is_string_seq_ptr_type(result))
            fprintf(o, "        string_seq_free((StringSeq*)(void*)_aether_r);\n");
    } else if (result && !result->c_alias && own_part_owns(gen, result)) {
        fprintf(o, "    ");
        own_emit_part(gen, result, type_is_sized_array(result) ? "_aether_r.a" : "_aether_r",
                      OWN_DROP);
    }
    fprintf(o, "        return (%s){0};\n    }\n    return _aether_r;\n}\n", ret_abi);
}

/* Parameter `k` of `sig` declared: `double at[4]` for a fixed array
 * (#4247), whose elements the stub spells as the function it calls does
 * (`own`): a `ptr[2]` is a `void*` array there, and an array of
 * AetherValue* is another type to C. */
static void emit_lib_param(FILE* o, const LibSig* sig, int k, int own) {
    Type* t = sig->ptypes[k];
    if (!abi_fixed_array_crosses(t))
        fprintf(o, "%s %s", sig->types[k], sig->names[k]);
    else if (own)
        fprintf(o, "%s", c_member_decl(t, sig->names[k]));
    else
        fprintf(o, "%s %s[%d]", sig->types[k], sig->names[k], t->array_size);
}

static void emit_lib_alias_stubs(CodeGenerator* gen, ASTNode* program) {
    if (!gen || !gen->emit_lib || !program) return;
    /* --emit=obj with --export: the object's interface is the exported
     * functions themselves, linked into a host's own build; the library
     * ABI (these stubs, the outcome and check hooks) would be one more set
     * of external symbols in every such object, colliding at the link. */
    if (codegen_obj_scope()) return;

    fprintf(gen->output, "\n/* --- aether_<name> alias stubs (--emit=lib) --- */\n");
    fprintf(gen->output, "#include <stdint.h>\n");
    fprintf(gen->output, "typedef struct AetherValue AetherValue;  /* opaque */\n");

    /* #996 --emit=csrc: header preamble (include guard + stdint). Each export's
     * prototype is written into the loop below. `string` params/returns cross
     * the ABI as `const char*` (aether_string_data-unwrapped), matching the
     * alias-stub contract. */
    if (gen->csrc_header_file) {
        fprintf(gen->csrc_header_file,
                "/* Auto-generated by aetherc --emit=csrc. The public C ABI of\n"
                " * this Aether library: aether_<name> catalog exports. */\n"
                "#ifndef AETHER_EMIT_CSRC_H\n#define AETHER_EMIT_CSRC_H\n"
                /* What the prototypes below name, so the header compiles by
                 * itself (#4247): size_t, which glibc's stdint.h does not
                 * declare, and the handle a `ptr` crosses as. */
                "#include <stddef.h>\n"
                "#include <stdint.h>\n"
                "typedef struct AetherValue AetherValue;  /* opaque */\n"
                /* #2146: a lane type in an exported signature names a
                 * vector typedef; the header must define it, or the
                 * consumer cannot compile the prototypes it was handed.
                 * The same spelling the generated C uses, eight lanes in
                 * the same form under the same flags (#3023: two halves
                 * for GCC on Win64 without optimization). */
                "#if defined(__GNUC__) || defined(__clang__)\n"
                "typedef float  AeF32x4 __attribute__((vector_size(16)));\n"
                "typedef double AeF64x2 __attribute__((vector_size(16)));\n"
                "typedef int32_t AeI32x4 __attribute__((vector_size(16)));\n"
                "typedef int64_t AeI64x2 __attribute__((vector_size(16)));\n"
                "typedef int16_t AeI16x8 __attribute__((vector_size(16)));\n"
                "#if defined(__AVX2__) && !(defined(_WIN32) && defined(__GNUC__) && \\\n"
                "    !defined(__clang__) && !defined(__OPTIMIZE__))\n"
                "typedef float   AeF32x8 __attribute__((vector_size(32), aligned(16)));\n"
                "typedef int32_t AeI32x8 __attribute__((vector_size(32), aligned(16)));\n"
                "typedef double  AeF64x4 __attribute__((vector_size(32), aligned(16)));\n"
                "typedef int64_t AeI64x4 __attribute__((vector_size(32), aligned(16)));\n"
                "#else\n"
                "typedef struct { AeF32x4 lo, hi; } AeF32x8;\n"
                "typedef struct { AeI32x4 lo, hi; } AeI32x8;\n"
                "typedef struct { AeF64x2 lo, hi; } AeF64x4;\n"
                "typedef struct { AeI64x2 lo, hi; } AeI64x4;\n"
                "#endif\n"
                "#endif\n"
                "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n");
        /* The program's main(), when it has one, as the entry-point pair
         * generate_main_function emits (not catalog functions: an Aether
         * importer must not bind a `main`). */
        int has_main = 0;
        for (int i = 0; i < program->child_count; i++)
            if (program->children[i] && program->children[i]->type == AST_MAIN_FUNCTION) has_main = 1;
        if (has_main && !gen->emit_exe) {
            fprintf(gen->csrc_header_file,
                    "/* The program's main(): run it, then stop it (docs/emit-lib.md). */\n"
                    "int aether_main(int argc, char** argv);\n"
                    "void aether_main_exit(void);\n\n");
        }
    }
    /* #2931: a `-> string` export hands its caller one reference to a
     * counted string (R3): the caller reads it with aether_string_data and
     * aether_string_length and gives it back through this function, to the
     * runtime that made it. */
    const char* release_sym = lib_string_release_symbol(gen);
    /* Weak, as aether_lib_meta: N --emit=lib TUs may link into one library. */
    fprintf(gen->output, "AETHER_WEAK_DEF void %s(const void* s) { string_release((const char*)s); }\n\n",
            release_sym);
    if (gen->csrc_header_file)
        fprintf(gen->csrc_header_file,
                "/* A `-> string` export returns a string the caller owns: read it with\n"
                " * aether_string_data() / aether_string_length(), then give it back. */\n"
                "const char* aether_string_data(const void* s);\n"
                "size_t aether_string_length(const void* s);\n"
                "void %s(const void* s);\n\n", release_sym);

    /* #2955, #2956: every export runs inside an execution frame
     * (runtime/aether_exec.h). An uncaught panic ends the call, not the
     * process, and the export returns its result's zero value; the caller
     * info, deadline and sandbox levels a nested call changes are back when
     * it returns; the outcome says how it ended. Through the generated
     * functions below an Aether importer reads the outcome of the library's
     * own runtime, which may not be its own. */
    const char* outcome_sym = lib_outcome_symbol(gen);
    /* The entry every stub makes, `fail` being how it returns its zero
     * value: the context saved with __builtin_setjmp in the stub's own
     * frame where the compiler has it (0.57 ns, against 2.85 for the C
     * library's setjmp on MinGW: aether_panic.h), else a frame's buf. */
    fprintf(gen->output,
            "extern AetherJmpFrame* aether_exec_enter(void);\n"
            "extern void aether_exec_leave(void);\n"
            "extern int aether_exec_leave_outcome(void);\n"
            "extern void aether_exec_failed(void);\n"
            "extern void aether_exec_ok(void);\n"
            "#ifndef AETHER_EXEC_STUB_ENTER\n"
            "#if AETHER_EXEC_BUILTIN_SJLJ\n"
            "extern void aether_exec_enter_at(void** buf, void (*jump)(void** buf));\n"
            /* The panic's way back, defined here so that this compiler and
             * its flags both lay out the buffer and read it: the layout
             * depends on -fcf-protection, which the runtime may have been
             * built with and this C not, or the reverse (aether_panic.h). */
            "__attribute__((noinline, noreturn, unused)) static void _aether_xjump(void** b) {\n"
            "    __builtin_longjmp(b, 1);\n"
            "}\n"
            "#define AETHER_EXEC_STUB_ENTER(fail) void* _aether_xb[5]; \\\n"
            "    if (__builtin_setjmp(_aether_xb)) { aether_exec_failed(); fail; } \\\n"
            "    aether_exec_enter_at(_aether_xb, _aether_xjump)\n"
            "#else\n"
            "#define AETHER_EXEC_STUB_ENTER(fail) AetherJmpFrame* _aether_x = aether_exec_enter(); \\\n"
            "    if (AETHER_SIGSETJMP(_aether_x->buf, 1)) { aether_exec_failed(); fail; }\n"
            "#endif\n"
            "#endif\n"
            "extern int aether_last_outcome(void);\n"
            "extern const char* aether_last_outcome_text(void);\n"
            "AETHER_WEAK_DEF int %s(void) { return aether_last_outcome(); }\n"
            "AETHER_WEAK_DEF const char* %s_text(void) { return aether_last_outcome_text(); }\n\n",
            outcome_sym, outcome_sym);
    /* #2957: the runtime ABI this C was made for. Compiled against the
     * headers of another Aether it does not build; linked or loaded against
     * another runtime, its first call finds out (aether_runtime_abi), and
     * every call then returns its zero value with AETHER_INCOMPATIBLE, its
     * code never run. A host can ask first, through <lib>_check. */
    const char* check_sym = lib_symbol_for(gen->lib_id, module_lib_package(), gen->source_file, "check");
    fprintf(gen->output,
            "#include \"aether_abi.h\"\n"
            "#if !defined(AETHER_RUNTIME_ABI_REV) || AETHER_VERSION_NUM != %d || AETHER_RUNTIME_ABI_REV != %d\n"
            "#error \"this C was generated by aetherc %s (runtime ABI %s), and is compiled against the "
            "runtime headers of another Aether: generate it again with that Aether's aetherc\"\n"
            "#endif\n"
            "extern void aether_exec_note_outcome(int outcome, const char* text);\n"
            "static _Atomic int _aether_lib_abi = 0;   /* 0 not yet asked, 1 the same, 2 another */\n"
            "static char _aether_lib_abi_why[320];\n"
            "static int _aether_lib_abi_check(void) {\n"
            "    const char* rt = aether_runtime_abi();\n"
            "    if (rt && strcmp(rt, AETHER_RUNTIME_ABI_ID) == 0) {\n"
            "        atomic_store_explicit(&_aether_lib_abi, 1, memory_order_relaxed);\n"
            "        return 1;\n"
            "    }\n"
            "    snprintf(_aether_lib_abi_why, sizeof(_aether_lib_abi_why),\n"
            "             \"the library was made for Aether runtime %%s and runs on %%s: rebuild it with the Aether \"\n"
            "             \"of the runtime it runs on\", AETHER_RUNTIME_ABI_ID, rt ? rt : \"(unknown)\");\n"
            "    if (atomic_exchange_explicit(&_aether_lib_abi, 2, memory_order_relaxed) != 2)\n"
            "        fprintf(stderr, \"aether: %%s\\n\", _aether_lib_abi_why);\n"
            "    return 0;\n"
            "}\n"
            "#define AETHER_LIB_ABI_GUARD(fail) \\\n"
            "    if (atomic_load_explicit(&_aether_lib_abi, memory_order_relaxed) != 1 && \\\n"
            "        (atomic_load_explicit(&_aether_lib_abi, memory_order_relaxed) == 2 || !_aether_lib_abi_check())) { \\\n"
            "        aether_exec_note_outcome(6 /* AETHER_INCOMPATIBLE */, _aether_lib_abi_why); fail; }\n"
            "AETHER_WEAK_DEF int %s(const char** why) {\n"
            "    int ok = atomic_load_explicit(&_aether_lib_abi, memory_order_relaxed) == 1 ||\n"
            "             (atomic_load_explicit(&_aether_lib_abi, memory_order_relaxed) == 0 && _aether_lib_abi_check());\n"
            "    if (why) *why = ok ? \"\" : _aether_lib_abi_why;\n"
            "    return ok ? 0 : -1;\n"
            "}\n\n",
            AETHER_VERSION_NUM, AETHER_RUNTIME_ABI_REV, AETHER_VERSION, AETHER_RUNTIME_ABI_ID, check_sym);
    /* The host API a C host reaches the library's runtime through (the
     * deadline, memory cap, caller, outcome and accounts) is kept by the
     * runtime itself, in aether_exec.c, which every library with a runtime
     * of its own links through these stubs (#3439). Kept here, it made a
     * library meant to bind to its host's runtime reference objects that
     * host never linked. */
    if (gen->csrc_header_file)
        fprintf(gen->csrc_header_file,
                "/* How the last call into an export on this thread ended: a zero\n"
                " * result with an outcome other than AETHER_OK (0) is not a result.\n"
                " * The constants are in libaether.h; see docs/embedding.md. */\n"
                "int aether_last_outcome(void);\n"
                "const char* aether_last_outcome_text(void);\n\n");

    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        ASTNode* fn = child;
        // Unwrap `export` declarations.
        if (child->type == AST_EXPORT_STATEMENT && child->child_count > 0) {
            fn = child->children[0];
        }
        if (!fn || fn->type != AST_FUNCTION_DEFINITION || !fn->value) continue;
        // Skip cloned-from-import functions (they're marked static and
        // are an implementation detail of the importer) unless they belong
        // to the package this library is (#2297), and the trailing-
        // underscore "private helper" convention: `foo_` means file-local.
        // Emitting an aether_<name> alias for it (a) leaks an internal name
        // into the public ABI, and (b) causes a duplicate-symbol link error
        // when two .ae files in the same --namespace bundle pick the same
        // helper name (they each generate their own alias). Closes #279.
        const char* alias = NULL;
        const char* pub_name = NULL;
        const char* pub_module = NULL;
        if (!lib_fn_identity(fn, &alias, &pub_name, &pub_module)) continue;
        /* A function written as several clauses is one export, its
         * dispatcher's, with its set's signature (#2644, #2665). */
        if (!lib_fn_is_export_head(program, fn)) continue;

        // Check that every param type is ABI-representable. When a
        // parameter's real type is a TYPED pointer (`*Struct`), the ABI type
        // stays the opaque `AetherValue*` (a C consumer cannot know the
        // struct), but the real function takes `Struct*`, so the wrapper
        // casts at the call, or GCC 14+ rejects the incompatible pointer.
        LibSig sig;
        const char* why = NULL;
        int ok = lib_fn_signature(gen, fn, &sig, &why);
        const char** param_names = sig.names;
        const char** param_casts = sig.casts;
        int param_count = sig.count;
        if (!ok && strcmp(why, "param") == 0) {
            const char* msg = "";
            msg = aether_internf(
                     "function '%s' has a parameter type that isn't representable in the --emit=lib ABI; skipping alias stub",
                     ast_written_name(fn));
            AetherError w = {NULL, NULL, fn->line, fn->column, msg,
                             "use int, long, uint64, float, bool, byte, string, ptr, a *Struct, a struct by value, a slice, a fixed array of these, or a fn(...) -> R function pointer in public API functions",
                             NULL, AETHER_ERR_NONE};
            aether_warning_report(&w);
            lib_sig_free(&sig);
            continue;
        }

        // Return type. If the function has a return-with-value but node_type
        // is void/unknown, fall back to int32_t (mirrors the internal rule
        // of defaulting unknown returns to int).
        //
        // EXCEPT: if the return type is non-NULL but a *tuple*, the
        // alias would emit a signature that doesn't match the function
        // (`int32_t aether_helper(...)` calling a `_tuple_int_int`
        // returner). Skip the alias entirely with the same warning the
        // parameter-side check uses. Closes #277.
        /* As the definition decides it, over every clause of a set (#2645). */
        Type* result = sig.result;
        /* #2931: a string result is the counted string's handle. */
        const char* ret_abi = result && result->kind == TYPE_STRING ? "const void*"
                              : abi_tuple_crosses(result) ? get_c_type(result)
                              : abi_slice_crosses(result) ? "AetherSlice"   /* #4158 */
                              : abi_fixed_array_crosses(result) ? c_result_type(result)   /* #4258 */
                                                          : get_abi_type(result);
        int returns_value = result != NULL;
        if (!ok && strcmp(why, "result") == 0) {
            /* #3808: lib_fn_signature refused the result type. */
            const char* msg = aether_internf(
                     "function '%s' returns a type that isn't representable in the --emit=lib ABI; "
                     "skipping alias stub", ast_written_name(fn));
            AetherError w = {NULL, NULL, fn->line, fn->column, msg,
                             "return int, long, uint64, float, bool, byte, string, ptr, a *Struct, a "
                             "struct by value, a tuple, a slice, a fixed array, or a fn(...) -> R "
                             "function pointer "
                             "from public API functions",
                             NULL, AETHER_ERR_NONE};
            aether_warning_report(&w);
            lib_sig_free(&sig);
            continue;
        }
        if (!ok) {
            const char* msg = "";
            msg = aether_internf(
                     "function '%s' returns a tuple; --emit=lib alias stub skipped (tuples aren't part of the public ABI)",
                     ast_written_name(fn));
            AetherError w = {NULL, NULL, fn->line, fn->column, msg,
                             "wrap the tuple-returning function with one that returns a single ABI-safe value if it should be exposed across the library boundary",
                             NULL, AETHER_ERR_NONE};
            aether_warning_report(&w);
            lib_sig_free(&sig);
            continue;
        }
        if (!ret_abi) {
            if (returns_value) {
                ret_abi = "int32_t";
            } else {
                ret_abi = "void";
            }
        }

        /* #2297: a by-value struct needs its layout, and a closure the
         * _AeClosure layout and calling convention, which a C header
         * consumer does not have: keep the export (an Aether importer
         * declares both) but leave the prototype out of the --emit=csrc
         * header, saying why. */
        int sig_has_struct_value = abi_is_struct_value(result);
        for (int k = 0; k < param_count && !sig_has_struct_value; k++)
            sig_has_struct_value = abi_is_struct_value(sig.ptypes[k]);

        // #996 --emit=csrc: mirror the public prototype into the header.
        if (gen->csrc_header_file && sig_has_struct_value) {
            fprintf(gen->csrc_header_file,
                    "/* %s passes a struct, closure, tuple or slice by value, which only an\n"
                    " * Aether importer declares (struct layouts are in the catalog's\n"
                    " * struct records); it is not in this header. */\n", alias);
        } else if (gen->csrc_header_file) {
            /* #4258: the struct an array result is returned in, once for
             * all the headers a C file includes. */
            if (abi_fixed_array_crosses(result))
                fprintf(gen->csrc_header_file,
                        "#ifndef AETHER_RESULT%s\n#define AETHER_RESULT%s\n"
                        "typedef struct { %s a[%d]; } %s;\n#endif\n",
                        ret_abi, ret_abi, get_abi_type(result->element_type), result->array_size,
                        ret_abi);
            fprintf(gen->csrc_header_file, "%s %s(", ret_abi, alias);
            if (param_count == 0) {
                fprintf(gen->csrc_header_file, "void");
            } else {
                for (int k = 0; k < param_count; k++) {
                    if (k > 0) fprintf(gen->csrc_header_file, ", ");
                    emit_lib_param(gen->csrc_header_file, &sig, k, 0);
                }
            }
            fprintf(gen->csrc_header_file, ");\n");
        }

        /* Emit, in an execution frame (#2955, #2956):
         *   RET aether_NAME(PARAMS) {
         *       AETHER_EXEC_STUB_ENTER(return (RET){0});
         *       RET _aether_r = NAME(args);
         *       aether_exec_leave();
         *       return _aether_r;
         *   } */
        fprintf(gen->output, "%s %s(", ret_abi, alias);
        if (param_count == 0) {
            fprintf(gen->output, "void");
        } else {
            for (int k = 0; k < param_count; k++) {
                if (k > 0) fprintf(gen->output, ", ");
                emit_lib_param(gen->output, &sig, k, 1);
            }
        }
        fprintf(gen->output, ") {\n");
        int stub_returns = strcmp(ret_abi, "void") != 0;
        int frameless = lib_export_frameless(gen, program, fn, result);
        /* #2957: none of its code runs on another runtime than its own. */
        if (stub_returns) fprintf(gen->output, "    AETHER_LIB_ABI_GUARD(return (%s){0});\n", ret_abi);
        else fprintf(gen->output, "    AETHER_LIB_ABI_GUARD(return);\n");
        if (frameless)
            ;   /* nothing can end it from outside its code */
        else if (stub_returns)
            fprintf(gen->output, "    AETHER_EXEC_STUB_ENTER(return (%s){0});\n", ret_abi);
        else
            fprintf(gen->output, "    AETHER_EXEC_STUB_ENTER(return);\n");
        fprintf(gen->output, "    ");
        if (stub_returns) fprintf(gen->output, "%s _aether_r = ", ret_abi);
        /* #2297: a typed struct pointer returns as the opaque AetherValue*;
         * cast, as the parameter side does, or GCC 14+ rejects the
         * incompatible pointer under -Werror. */
        int ret_is_typed_ptr = (result && result->kind == TYPE_PTR &&
                                result->element_type &&
                                result->element_type->kind == TYPE_STRUCT);
        if (ret_is_typed_ptr) fprintf(gen->output, "(AetherValue*)");
        /* The function as its definition spells it: a @c_callback one is
         * the symbol its annotation binds (#2666), and a name a libc
         * symbol takes is renamed (safe_c_name). */
        ASTNode* cb_def = fn_c_callback_def(gen, fn);
        /* An @inline export's always-inline body, which C puts here (#3849). */
        fprintf(gen->output, "%s(", fn_inline_split(fn) ? fn_inline_body_name(fn)
                                    : fn_own_body_split(gen, fn) ? fn_own_body_name(fn)
                                    : cb_def ? c_callback_symbol(cb_def) : safe_c_name(fn->value));
        for (int k = 0; k < param_count; k++) {
            if (k > 0) fprintf(gen->output, ", ");
            /* Cast the opaque AetherValue* back to the real `Struct*` the
             * function declares, so a typed struct-pointer parameter links
             * cleanly under -Wincompatible-pointer-types (GCC 14+ -Werror). */
            if (param_casts[k]) {
                fprintf(gen->output, "(%s)%s", param_casts[k], param_names[k]);
            } else {
                fprintf(gen->output, "%s", param_names[k]);
            }
        }
        fprintf(gen->output, ");\n");
        if (frameless)
            fprintf(gen->output, "    aether_exec_ok();\n%s}\n", stub_returns ? "    return _aether_r;\n" : "");
        else if (stub_returns)
            emit_lib_stub_return(gen, result, ret_abi);
        else
            fprintf(gen->output, "    aether_exec_leave();\n}\n");
        lib_sig_free(&sig);
    }

    /* #2349: an exported builder of a package module. A builder's ABI is its
     * parameters plus the trailing `void* _builder` config the call site's
     * trailing block fills; the merged clone is static, so the library
     * exports a wrapper with the same C signature under the package symbol,
     * aether_<module>__<name>, which the importer's stub binds. */
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* b = program->children[i];
        if (b && b->type == AST_EXPORT_STATEMENT && b->child_count > 0) b = b->children[0];
        if (!b || b->type != AST_BUILDER_FUNCTION || !b->value || !b->is_imported) continue;
        AetherModule* m = module_lib_package_module_of(b);
        if (!m) continue;
        const char* base = lib_pkg_base_name(m, b->value);
        if (!lib_pkg_exports(m, base)) continue;
        int ok = 1;
        for (int p = 0; p < b->child_count; p++) {
            ASTNode* c = b->children[p];
            if (!c || c->type == AST_GUARD_CLAUSE) continue;
            if (c->type == AST_BLOCK) break;
            if (c->type != AST_VARIABLE_DECLARATION && c->type != AST_PATTERN_VARIABLE) { ok = 0; break; }
        }
        if (!ok) {
            const char* msg = "";
            msg = aether_internf(
                     "builder '%s' in package module '%s' has a pattern parameter; "
                     "it is not exported by the package library", base, m->name);
            AetherError w = {NULL, NULL, b->line, b->column, msg,
                             "give the builder plain named parameters", NULL, AETHER_ERR_NONE};
            aether_warning_report(&w);
            continue;
        }
        const char* sym = lib_pkg_symbol(m, base);
        /* The return type, chosen exactly as the builder's own definition
         * chooses it (codegen_func.c), so the two prototypes agree. */
        Type* rt = b->node_type;
        int unannotated = (!rt || rt->kind == TYPE_VOID || rt->kind == TYPE_UNKNOWN);
        int returns = 1;
        const char* bret = "void";
        if (unannotated && has_return_value(b)) bret = "int";
        else if (unannotated) returns = 0;
        else bret = c_result_type(rt);
        fprintf(gen->output, "%s", bret);
        fprintf(gen->output, " %s(", sym);
        int np = 0;
        for (int p = 0; p < b->child_count; p++) {
            ASTNode* c = b->children[p];
            if (!c || c->type == AST_GUARD_CLAUSE) continue;
            if (c->type == AST_BLOCK) break;
            if (np++) fprintf(gen->output, ", ");
            if (is_fnptr_type(c->node_type)) {
                emit_fnptr_decl(gen, c->node_type, c->value);
            } else {
                fprintf(gen->output, "%s", c_member_decl(c->node_type, c->value));
            }
        }
        /* In an execution frame, as the alias stubs (#2955, #2956). */
        fprintf(gen->output, "%svoid* _builder) {\n", np ? ", " : "");
        if (returns) fprintf(gen->output, "    AETHER_LIB_ABI_GUARD(return (%s){0});\n", bret);
        else fprintf(gen->output, "    AETHER_LIB_ABI_GUARD(return);\n");
        if (returns)
            fprintf(gen->output, "    AETHER_EXEC_STUB_ENTER(return (%s){0});\n", bret);
        else
            fprintf(gen->output, "    AETHER_EXEC_STUB_ENTER(return);\n");
        if (returns) fprintf(gen->output, "    %s _aether_r = %s(", bret, b->value);
        else fprintf(gen->output, "    %s(", b->value);
        for (int p = 0; p < b->child_count; p++) {
            ASTNode* c = b->children[p];
            if (!c || c->type == AST_GUARD_CLAUSE) continue;
            if (c->type == AST_BLOCK) break;
            fprintf(gen->output, "%s, ", c->value);
        }
        fprintf(gen->output, "_builder);\n");
        if (returns && unannotated)
            emit_lib_stub_return(gen, NULL, bret);
        else if (returns)
            emit_lib_stub_return(gen, rt, bret);
        else
            fprintf(gen->output, "    aether_exec_leave();\n}\n");
    }

    /* #996 --emit=csrc: close the header guard. */
    if (gen->csrc_header_file) {
        fprintf(gen->csrc_header_file,
                "\n#ifdef __cplusplus\n}\n#endif\n#endif /* AETHER_EMIT_CSRC_H */\n");
    }
}

// --emit=lib symbol-catalog metadata (issue #403, MVP).
//
// Append to every library build:
//
//   * a static array of AetherLibFunction entries — one per
//     exported function (the same functions emit_lib_alias_stubs
//     wraps), carrying Aether name / C symbol / signature / source
//     file / source line.
//   * a static AetherLibMeta struct wrapping the array + schema
//     metadata.
//   * `aether_lib_meta()` — the public entry point. Consumers
//     dlsym for "aether_lib_meta" and call it.
//
// The schema is stable C structs of `const char*` and `int`. No
// dynamic allocation, no parsing, no JSON. Plain dlsym + struct
// walk. Mirrors the host-side declaration in runtime/aether_lib_meta.h.
//
// Tooling: `ae lib-info <path>` dlopens an artifact and prints the
// metadata in human-readable form. Same data is callable from any
// FFI consumer (Python ctypes, Java Panama, Ruby Fiddle, hand-rolled
// dlsym).
//
// v1 emits function entries only. The struct's `closure_count` /
// `closures` slots are reserved at zero/NULL so v2 can extend
// (closure-context records — captures + capture types per closure
// reachable from an export) without an ABI break.
/* A malloc'd string that grows as text is appended: the catalog signatures
 * below are as long as their parameter lists and type names (#2539). */
typedef struct { char* s; size_t len; size_t cap; } CgText;

static void cg_text_put(CgText* b, const char* s) {
    size_t n = strlen(s);
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap : 128;
        while (ncap < b->len + n + 1) ncap *= 2;
        b->s = (char*)aether_xrealloc(b->s, ncap);
        b->cap = ncap;
    }
    memcpy(b->s + b->len, s, n + 1);
    b->len += n;
}

/* An upper bound on the length of `t` spelled by type_to_aether_source:
 * each type it visits writes its names plus a few fixed characters
 * (`Isolated[...]`, `fn(...) -> `, `[N]`, a separator). */
static size_t cg_type_source_bound(const Type* t) {
    if (!t) return 0;
    size_t n = 48;
    if (t->c_alias) n += strlen(t->c_alias);
    if (t->struct_name) n += strlen(t->struct_name);
    if (t->index_enum_name) n += strlen(t->index_enum_name);
    switch (t->kind) {
        case TYPE_PTR:
            if (t->element_type && t->element_type->struct_name)
                n += strlen(t->element_type->struct_name);
            break;
        case TYPE_ARRAY: case TYPE_OPTIONAL: case TYPE_ISOLATED: case TYPE_BITSET:
            n += cg_type_source_bound(t->element_type);
            break;
        case TYPE_FUNCTION:
            for (int i = 0; i < t->param_count && t->param_types; i++)
                n += cg_type_source_bound(t->param_types[i]);
            n += cg_type_source_bound(t->return_type);
            break;
        case TYPE_TUPLE:
            for (int i = 0; i < t->tuple_count && t->tuple_types; i++)
                n += cg_type_source_bound(t->tuple_types[i]);
            break;
        default:
            break;
    }
    return n;
}

/* `t` as Aether source (type_to_aether_source), interned, or NULL when it
 * has no spelling. The buffer is sized to the type, so a failure means no
 * spelling, never a long name that did not fit. */
static const char* cg_type_source(const Type* t) {
    size_t cap = cg_type_source_bound(t) + 1;
    char* buf = (char*)aether_xrealloc(NULL, cap);
    /* A distinct type as its base: the catalog carries a layout, and the
     * importer would need the distinct type's definition to name it. */
    const char* r = type_to_aether_source_base(t, buf, cap) ? cg_intern(buf) : NULL;
    free(buf);
    return r;
}

/* #4101, #4102: the distinct types a library declares and exports, which
 * its catalog records (schema 1.14) and its source signatures name. Set by
 * emit_lib_metadata before the signatures are written. */
static const char** s_lib_distinct_names = NULL;
static int s_lib_distinct_count = 0;
static int s_lib_distinct_named = 0;   /* a source signature or a struct field named one */
/* Schema 1.17: a call default names a function of another module of the
 * package, by the catalog's name for it (pk_math__vec3_one). */
static int s_lib_default_across = 0;

static const char* lib_distinct_name_of(const Type* t, void* ctx) {
    (void)ctx;
    if (!t || !t->distinct_name) return NULL;
    for (int i = 0; i < s_lib_distinct_count; i++) {
        if (strcmp(s_lib_distinct_names[i], t->distinct_name) == 0) {
            s_lib_distinct_named = 1;
            return s_lib_distinct_names[i];
        }
    }
    /* std.quote's Tree (quote_is_tree_type): an export taking one takes a
     * trailing quote, which its importer can give only through that type. */
    if (t->kind == TYPE_PTR && strcmp(t->distinct_name, "Tree") == 0) {
        s_lib_distinct_named = 1;
        return "quote.Tree";
    }
    return NULL;
}

/* `t` as a catalog source signature spells it: as cg_type_source, except
 * that a distinct type the library declares, or std.quote's Tree, keeps its
 * name, so the importer keeps its identity and its cast rules. */
static const char* cg_type_source_sig(const Type* t) {
    size_t cap = cg_type_source_bound(t) + 64;
    char* buf = (char*)aether_xrealloc(NULL, cap);
    const char* r = type_to_aether_source_named(t, buf, cap, lib_distinct_name_of, NULL)
                    ? cg_intern(buf) : NULL;
    free(buf);
    return r;
}

/* Build a function's descriptive signature `(type1, type2, ...) -> retType`
 * as a malloc'd string the caller frees. Single source of truth for both the
 * C-literal catalog and the JSON catalog. Each type_to_string result (a
 * pointer into a shared static buffer) is copied into the text immediately,
 * so a later type_to_string call can't clobber an earlier field. */
static char* fn_signature_string(CodeGenerator* gen, ASTNode* fn) {
    CgText b = {NULL, 0, 0};
    cg_text_put(&b, "(");
    /* A parameter per position, a function written as several clauses
     * with its set's types and result (#2665). */
    int npos = fn_param_count(fn);
    for (int pos = 0; pos < npos; pos++) {
        Type* t = fn_param_type_at(gen, fn, pos);
        if (pos > 0) cg_text_put(&b, ", ");
        cg_text_put(&b, t ? type_to_string(t) : "unknown");
    }
    cg_text_put(&b, ") -> ");
    /* A function that returns nothing renders as "void" rather than
     * leaking the internal "UNKNOWN" tag through the diagnostic; one with
     * no `-> T` that returns a value is `int` (fn_result_type). */
    Type* result = fn_result_type(gen, fn);
    cg_text_put(&b, result ? type_to_string(result) : "void");
    return b.s;
}

static void emit_lib_metadata_signature_for(CodeGenerator* gen, FILE* out, ASTNode* fn) {
    /* Format: `(type1, type2, ...) -> retType`, the same shape that
     * docs/stdlib-reference.md uses. The signature is descriptive, not
     * parseable; consumers use it for display and switch on c_symbol for
     * actual dispatch. */
    char* s = fn_signature_string(gen, fn);
    fputs(s, out);
    free(s);
}

/* Emit `s` as a JSON string literal (surrounding quotes included) with full
 * RFC 8259 escaping. NULL renders as an empty string. Unlike the C-literal
 * escaper this must also escape control characters and is used for fields
 * that can carry arbitrary bytes (source paths with backslashes on Windows,
 * const string values). */
static void emit_json_string(FILE* out, const char* s) {
    if (!s) { fputs("\"\"", out); return; }
    fputc('"', out);
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        switch (*p) {
            case '"':  fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\b': fputs("\\b", out);  break;
            case '\f': fputs("\\f", out);  break;
            case '\n': fputs("\\n", out);  break;
            case '\r': fputs("\\r", out);  break;
            case '\t': fputs("\\t", out);  break;
            default:
                if (*p < 0x20) fprintf(out, "\\u%04x", *p);
                else fputc(*p, out);
                break;
        }
    }
    fputc('"', out);
}

static void emit_lib_metadata_c_string_literal(FILE* out, const char* s) {
    /* Defensive C-string emission. NULL → "" so consumers never see
     * a null pointer in metadata fields they expected to be a
     * string. Backslash and double-quote get the standard escape;
     * everything else passes through (Aether identifiers and type
     * names are restricted to ASCII printable). */
    if (!s) { fputs("\"\"", out); return; }
    fputc('"', out);
    for (const char* p = s; *p; p++) {
        switch (*p) {
            case '\n': fputs("\\n", out); continue;
            case '\t': fputs("\\t", out); continue;
            case '\r': fputs("\\r", out); continue;
            case '\\': case '"': fputc('\\', out); break;
            default: break;
        }
        fputc(*p, out);
    }
    fputc('"', out);
}

/* Resolve a variable's source-level Type* within a function's AST, for
 * rendering closure-capture types in the lib metadata (v2). Checks the
 * function's parameters first, then top-level declarations in its body.
 * Returns NULL when the name can't be resolved (caller renders "ptr"). */
static Type* find_var_type_in_function(ASTNode* fn, const char* name) {
    if (!fn || !name) return NULL;
    ASTNode* body = NULL;
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode* c = fn->children[i];
        if (!c) continue;
        if (c->type == AST_BLOCK) { body = c; break; }
        if ((c->type == AST_VARIABLE_DECLARATION || c->type == AST_PATTERN_VARIABLE) &&
            c->value && strcmp(c->value, name) == 0) {
            return c->node_type;
        }
    }
    if (!body) return NULL;
    for (int i = 0; i < body->child_count; i++) {
        ASTNode* s = body->children[i];
        if (!s) continue;
        if (s->type == AST_VARIABLE_DECLARATION && s->value &&
            strcmp(s->value, name) == 0) {
            if (s->node_type) return s->node_type;
            if (s->child_count > 0 && s->children[0]) return s->children[0]->node_type;
        }
    }
    return NULL;
}

/* Local copy of "first return expression in a subtree" — the codegen_expr
 * version is static to that TU. Used only for best-effort closure return
 * type rendering in the lib metadata. */
static ASTNode* meta_find_return_expr(ASTNode* node) {
    if (!node) return NULL;
    if (node->type == AST_RETURN_STATEMENT && node->child_count > 0) return node->children[0];
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* f = meta_find_return_expr(node->children[i]);
        if (f) return f;
    }
    return NULL;
}

/* Render a closure literal's signature as "|T1, T2| -> R" from its AST.
 * The closure node's resolved node_type is unreliable at metadata-emit
 * time (params/return are resolved lazily during closure codegen), so
 * we read the AST_CLOSURE_PARAM children directly and best-effort the
 * return type. Returns a malloc'd string the caller frees. */
static char* render_closure_sig_ast(ASTNode* cnode) {
    CgText b = {NULL, 0, 0};
    cg_text_put(&b, "|");
    int first = 1;
    for (int i = 0; i < cnode->child_count; i++) {
        ASTNode* p = cnode->children[i];
        if (!p || p->type != AST_CLOSURE_PARAM) continue;
        if (!first) cg_text_put(&b, ", ");
        first = 0;
        cg_text_put(&b, p->node_type ? type_to_string(p->node_type) : "?");
    }
    /* Return type: prefer the closure type's return slot; otherwise the
     * type of the body's return/arrow expression; default void. */
    const char* rt = "void";
    if (cnode->node_type && cnode->node_type->kind == TYPE_FUNCTION &&
        cnode->node_type->return_type &&
        cnode->node_type->return_type->kind != TYPE_UNKNOWN &&
        cnode->node_type->return_type->kind != TYPE_VOID) {
        rt = type_to_string(cnode->node_type->return_type);
    } else {
        /* Locate the body: an AST_BLOCK (statement body) or a bare
         * expression child (arrow body). Render the return/arrow expr's
         * type when known; "?" when a value is returned but its type
         * isn't resolved yet (closure bodies type-check lazily); "void"
         * only when there is genuinely no return value. */
        ASTNode* rexpr = NULL;
        int has_value = 0;
        for (int i = cnode->child_count - 1; i >= 0; i--) {
            ASTNode* b = cnode->children[i];
            if (!b || b->type == AST_CLOSURE_PARAM) continue;
            if (b->type == AST_BLOCK) {
                rexpr = meta_find_return_expr(b);
                has_value = (rexpr != NULL);
            } else {
                rexpr = b;          /* arrow body expression */
                has_value = 1;
            }
            break;
        }
        if (has_value) {
            rt = (rexpr && rexpr->node_type &&
                  rexpr->node_type->kind != TYPE_UNKNOWN &&
                  rexpr->node_type->kind != TYPE_VOID)
                     ? type_to_string(rexpr->node_type) : "?";
        }
    }
    /* rt may point at type_to_string's static buffer; append it before
     * anything else can clobber it. */
    cg_text_put(&b, "| -> ");
    cg_text_put(&b, rt);
    return b.s;
}

/* Map an exported const's Type* to the catalog `type` string (v3). Returns
 * NULL for kinds we don't carry across the boundary (arrays, structs, ptr,
 * etc.) so the caller skips the record rather than emit a half-truth. */
static const char* lib_const_type_string(Type* t) {
    if (!t) return NULL;
    switch (t->kind) {
        case TYPE_INT:    return "int";
        case TYPE_INT64:  return "long";
        case TYPE_BOOL:   return "bool";
        case TYPE_STRING: return "string";
        case TYPE_FLOAT:
        case TYPE_LONGDOUBLE: return "float";
        default:          return NULL;
    }
}

/* Render an exported const's value expression to a source-ready Aether
 * literal, written into `out` as a C-string literal (the rehydrated stub
 * drops it verbatim after `const NAME = `). Strings are re-quoted and
 * escaped; numbers/bools pass through. Returns 1 if it could render a
 * scalar/string literal, 0 otherwise (caller skips the const). Only a bare
 * `AST_LITERAL` is rendered — a const whose RHS is an expression (`A + 1`,
 * a call) is conservatively skipped rather than mis-rendered. */
/* The program's file-scope constant named `name` (not a module `var`, a C
 * header's or a function's), or NULL. */
static ASTNode* lib_const_named(ASTNode* program, const char* name) {
    for (int i = 0; program && name && i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (cd && cd->type == AST_EXPORT_STATEMENT && cd->child_count > 0) cd = cd->children[0];
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value || cd->child_count == 0 ||
            strcmp(cd->value, name) != 0)
            continue;
        if (cd->annotation && (strcmp(cd->annotation, "global_var") == 0 ||
                               strcmp(cd->annotation, "c_import_const") == 0 ||
                               strcmp(cd->annotation, "array_const") == 0))
            return NULL;
        return cd;
    }
    return NULL;
}

/* A copy of the initializer `e` with each constant it names replaced by a
 * copy of that constant's own initializer, at any depth (a cycle or past 32
 * levels is left named). */
static ASTNode* lib_const_inlined(ASTNode* e, ASTNode* program, int depth) {
    if (!e) return NULL;
    if (e->type == AST_IDENTIFIER && depth < 32) {
        ASTNode* cd = lib_const_named(program, e->value);
        if (cd && cd->children[0] != e) return lib_const_inlined(cd->children[0], program, depth + 1);
    }
    ASTNode* c = clone_ast_node(e);
    for (int i = 0; i < c->child_count; i++) {
        ASTNode* inner = lib_const_inlined(e->children[i], program, depth);
        free_ast_node(c->children[i]);
        c->children[i] = inner;
    }
    return c;
}

/* #3892's review: a constant's catalog value is its initializer as a
 * literal. One written as an expression over other constants (`const
 * DERIVED = BASE + 1`) was not a literal there, and the catalog recorded
 * "": the optimizer folds arithmetic on literals, and BASE is a name. Its
 * value is the same fold over the constants it names, each replaced by its
 * own initializer: optimize_constant_folding, which computes in the kind the
 * generated C computes in (an `int` wraps at 32 bits). What it does not
 * fold to a literal (an operator it leaves to the C compiler, a duration)
 * stays "", as docs/emit-lib.md says. */
static char* lib_const_literal_text(ASTNode* val, Type* t) {
    CgText b = {NULL, 0, 0};
    if (!val || val->type != AST_LITERAL || !val->value || !t) return NULL;
    if (t->kind == TYPE_STRING) {
        /* A quoted, escaped Aether string literal, so the stub's `const
         * NAME = "..."` is one: a backslash and a quote are escaped for it. */
        cg_text_put(&b, "\"");
        for (const char* p = val->value; *p; p++) {
            unsigned char ch = (unsigned char)*p;
            char one[8];
            if (*p == '\\' || *p == '"') snprintf(one, sizeof(one), "\\%c", *p);
            else if (*p != '\n' && *p != '\t' && *p != '\r' && (ch < 0x20 || ch == 0x7F))
                snprintf(one, sizeof(one), "\\x%02x", ch);
            else snprintf(one, sizeof(one), "%c", *p);
            cg_text_put(&b, one);
        }
        cg_text_put(&b, "\"");
        return b.s;
    }
    if (t->kind == TYPE_BOOL || t->kind == TYPE_INT || t->kind == TYPE_INT64 ||
        t->kind == TYPE_FLOAT || t->kind == TYPE_LONGDOUBLE) {
        /* Numeric / bool literal: the source token is already a valid Aether
         * literal (incl. 0x / 0o / 0b prefixes, which Aether re-accepts). */
        cg_text_put(&b, val->value);
        return b.s;
    }
    return NULL;
}

/* The constant's value as the catalog records it; the caller frees it. */
static char* lib_const_value_text(ASTNode* program, ASTNode* val, Type* t) {
    if (!val || !t) return NULL;
    if (val->type == AST_LITERAL) return lib_const_literal_text(val, t);
    ASTNode* folded = optimize_constant_folding(lib_const_inlined(val, program, 0));
    char* text = folded ? lib_const_literal_text(folded, t) : NULL;
    /* A negative number, `-1` or `-1.5`, is a minus over a literal, which
     * the fold leaves as it is: the catalog recorded "" and the importer's
     * stub read `const ALL_LAYERS =` with no value (Ae3D's physics). */
    if (!text && folded && folded->type == AST_UNARY_EXPRESSION && folded->value &&
        strcmp(folded->value, "-") == 0 && folded->child_count == 1 && folded->children[0] &&
        folded->children[0]->type == AST_LITERAL && folded->children[0]->value &&
        (t->kind == TYPE_INT || t->kind == TYPE_INT64 || t->kind == TYPE_FLOAT ||
         t->kind == TYPE_LONGDOUBLE)) {
        const char* lit = folded->children[0]->value;
        CgText b = {NULL, 0, 0};
        if (lit[0] != '-') cg_text_put(&b, "-");
        cg_text_put(&b, lit[0] == '-' ? lit + 1 : lit);
        text = b.s;
    }
    free_ast_node(folded);
    return text;
}

/* ---- The catalog's plain copy ----
 *
 * The tables aether_lib_meta() returns are reached through pointers the
 * loader fills in, so reading them means loading the library, and a library
 * built for another machine cannot be loaded here. This is the same catalog
 * as one run of text fields, each ended by a NUL, which `ae` finds in the
 * file (ae_catalog_read in tools/ae.c, which reads the fields in the order
 * emit_lib_plain_catalog writes them). In C it is a struct of char arrays: C
 * compilers limit the length of one string literal. */
typedef struct { CgText members; CgText inits; CgText lit; size_t len; int chunks; } PlainCatalog;

static void plain_flush(PlainCatalog* p) {
    if (!p->len) return;
    char m[64];
    snprintf(m, sizeof(m), " char c%d[%lu];", p->chunks++, (unsigned long)p->len);
    cg_text_put(&p->members, m);
    cg_text_put(&p->inits, "    ");
    cg_text_put(&p->inits, p->lit.s);
    cg_text_put(&p->inits, ",\n");
    p->lit.len = 0;
    p->lit.s[0] = '\0';
    p->len = 0;
}

/* A field; NULL is a field of its own, apart from "". */
static void plain_put(PlainCatalog* p, const char* s) {
    if (!s) s = "\001";
    cg_text_put(&p->lit, p->len ? " \"\\0\" \"" : "\"");
    for (const char* c = s; *c; c++) {
        char one[8];
        if (*c == '\\' || *c == '"') snprintf(one, sizeof(one), "\\%c", *c);
        else if ((unsigned char)*c < 0x20) snprintf(one, sizeof(one), "\\%03o", (unsigned char)*c);
        else snprintf(one, sizeof(one), "%c", *c);
        cg_text_put(&p->lit, one);
    }
    cg_text_put(&p->lit, "\"");
    p->len += strlen(s) + 1;
    if (p->len >= 2000) plain_flush(p);
}

static void plain_int(PlainCatalog* p, int n) {
    char b[16];
    snprintf(b, sizeof(b), "%d", n);
    plain_put(p, b);
}

/* The program's value of a macro the C is compiled with. */
static void plain_macro(PlainCatalog* p, const char* macro) {
    plain_flush(p);
    char m[128];
    snprintf(m, sizeof(m), " char c%d[sizeof(%s)];", p->chunks++, macro);
    cg_text_put(&p->members, m);
    cg_text_put(&p->inits, "    ");
    cg_text_put(&p->inits, macro);
    cg_text_put(&p->inits, ",\n");
}

/* ---- #2297: struct records and source signatures (schema 1.3) ----
 *
 * An importer of a binary library re-declares, from the catalog, the
 * structs the library's exports use, so it can name them, pass them by
 * value and reach their fields, with the C layout the library was built
 * with (same fields, same codegen). A record carries each field's name and
 * its type as Aether source (type_to_aether_source), which the importer's
 * parser reads back to the same type. */

static ASTNode* lib_struct_def_named(ASTNode* program, const char* name) {
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        if (d && d->type == AST_STRUCT_DEFINITION && d->value && strcmp(d->value, name) == 0)
            return d;
    }
    return NULL;
}

/* Can `sd` be re-declared from a record? A plain Aether struct or an
 * `extern struct` with a layout; not an opaque or header-imported one
 * (no layout to carry), and every field an ordinary field whose type has
 * a source spelling. `why` names the first obstacle. */
static int lib_struct_recordable(ASTNode* sd, const char** why) {
    if (sd->annotation &&
        strcmp(sd->annotation, "extern") != 0 &&
        strcmp(sd->annotation, "extern_packed") != 0) {
        *why = "it is an opaque or header-defined type, with no layout to carry";
        return 0;
    }
    for (int f = 0; f < sd->child_count; f++) {
        ASTNode* fld = sd->children[f];
        if (!fld) continue;
        if (fld->type != AST_STRUCT_FIELD) {
            *why = "it has a union or nested anonymous field";
            return 0;
        }
        if (fld->bit_width > 0) {
            *why = "it has a bit-width field";
            return 0;
        }
        if (!cg_type_source(fld->node_type)) {
            *why = "a field's type has no source spelling (a sum type)";
            return 0;
        }
    }
    return 1;
}

/* Add the struct `name` and, transitively, the structs its fields name. */
static void lib_struct_collect(ASTNode* program, const char* name,
                               ASTNode** out, int* count, int cap);

static void lib_struct_collect_type(ASTNode* program, Type* t,
                                    ASTNode** out, int* count, int cap) {
    if (!t) return;
    switch (t->kind) {
        case TYPE_STRUCT:
            if (t->struct_name) lib_struct_collect(program, t->struct_name, out, count, cap);
            break;
        case TYPE_PTR: case TYPE_ARRAY: case TYPE_OPTIONAL: case TYPE_ISOLATED:
            lib_struct_collect_type(program, t->element_type, out, count, cap);
            break;
        case TYPE_FUNCTION:
            for (int i = 0; i < t->param_count && t->param_types; i++)
                lib_struct_collect_type(program, t->param_types[i], out, count, cap);
            lib_struct_collect_type(program, t->return_type, out, count, cap);
            break;
        case TYPE_TUPLE:
            for (int i = 0; i < t->tuple_count && t->tuple_types; i++)
                lib_struct_collect_type(program, t->tuple_types[i], out, count, cap);
            break;
        default:
            break;
    }
}

static void lib_struct_collect(ASTNode* program, const char* name,
                               ASTNode** out, int* count, int cap) {
    for (int i = 0; i < *count; i++)
        if (strcmp(out[i]->value, name) == 0) return;
    ASTNode* sd = lib_struct_def_named(program, name);
    if (!sd || *count >= cap) return;
    out[(*count)++] = sd;
    for (int f = 0; f < sd->child_count; f++) {
        ASTNode* fld = sd->children[f];
        if (fld && fld->type == AST_STRUCT_FIELD)
            lib_struct_collect_type(program, fld->node_type, out, count, cap);
    }
}

/* #4260: an enum a library's catalog records, `members` as Aether source
 * with every value written out (`Red = 0, Green = 1`). */
typedef struct {
    const char* cname;
    const char* name;
    const char* module;   /* "" outside a package */
    const char* members;
} LibEnum;

typedef struct { LibEnum* v; int count, cap; } LibEnums;

/* The members of `def` with their values, or NULL when one's value is not
 * known here. */
static const char* lib_enum_members(ASTNode* program, ASTNode* def) {
    CgText b = {NULL, 0, 0};
    cg_text_put(&b, "");
    int64_t next = 0;
    int n = 0;
    for (int i = 0; i < def->child_count; i++) {
        ASTNode* m = def->children[i];
        if (!m || m->type != AST_ENUM_MEMBER || !m->value) continue;
        if (m->child_count > 0 && m->children[0] &&
            !contract_eval_int64(m->children[0], program, &next)) {
            free(b.s);
            return NULL;
        }
        cg_text_put(&b, cg_internf("%s%s = %lld", n++ ? ", " : "", m->value, (long long)next));
        next++;
    }
    const char* r = cg_intern(b.s);
    free(b.s);
    return r;
}

static void lib_enum_add(ASTNode* program, const char* cname, LibEnums* out) {
    for (int i = 0; i < out->count; i++)
        if (strcmp(out->v[i].cname, cname) == 0) return;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        if (!d || d->type != AST_ENUM_DEFINITION || !d->value || strcmp(d->value, cname) != 0) continue;
        const char* members = lib_enum_members(program, d);
        if (!members) return;
        if (out->count == out->cap) {
            out->cap = out->cap ? out->cap * 2 : 8;
            out->v = aether_xrealloc(out->v, (size_t)out->cap * sizeof(LibEnum));
        }
        const char* name = d->value;
        const char* owner = module_lib_package() ? module_enum_owner(d->value, &name) : NULL;
        LibEnum e = { d->value, owner ? name : d->value, owner ? owner : "", members };
        out->v[out->count++] = e;
        return;
    }
}

/* Every enum type `t` names. */
static void lib_enum_collect(ASTNode* program, const Type* t, LibEnums* out) {
    if (!t) return;
    if (t->kind == TYPE_ENUM && t->struct_name) lib_enum_add(program, t->struct_name, out);
    if (t->index_enum_name) lib_enum_add(program, t->index_enum_name, out);
    if (t->kind == TYPE_PTR) return;   /* `*T` names a struct, collected as one */
    lib_enum_collect(program, t->element_type, out);
    lib_enum_collect(program, t->return_type, out);
    for (int i = 0; i < t->param_count && t->param_types; i++)
        lib_enum_collect(program, t->param_types[i], out);
    for (int i = 0; i < t->tuple_count && t->tuple_types; i++)
        lib_enum_collect(program, t->tuple_types[i], out);
}

/* `(name: T, ...) -> R` in Aether source, or NULL when a type has no
 * spelling. Malloc'd; the caller frees. */
/* #3013: what the export at parameter position `pos` does with a `ptr`
 * (`@keep `, `@into `, as the source spells it before the type), or "".
 * Any clause of a set that declares it declares it for the set. */
static const char* fn_param_mode_at(CodeGenerator* gen, ASTNode* fn, int pos) {
    const DefClauses* dc = gen ? fn_def_clause_set(gen->program, fn) : NULL;
    int n = dc ? dc->count : 1;
    for (int c = 0; c < n; c++) {
        ASTNode* p = fn_param_at(dc ? dc->nodes[c] : fn, pos);
        if (!p) continue;
        if (annotation_has_marker(p->annotation, "keep_param")) return "@keep ";
        if (annotation_has_marker(p->annotation, "into_param")) return "@into ";
    }
    return "";
}

/* A default written as arithmetic over number literals (`0.0 - 1.0`,
 * `2 * 3 + 1`): its value, integer or float. The optimizer's folding leaves
 * a parameter's default as written (its literals carry a type the folder
 * does not take), so a library recorded no default for it and an importer
 * had to pass the argument (Ae3D's motion.hit). 0 for anything else. */
static int lib_default_number(const ASTNode* n, int* is_float, long long* iv, double* fv) {
    if (!n) return 0;
    if (n->type == AST_LITERAL && n->value) {
        if (!strcmp(n->value, "true") || !strcmp(n->value, "false")) return 0;
        if (n->node_type && n->node_type->kind == TYPE_STRING) return 0;
        const char* v = n->value;
        char* end = NULL;
        int hex = v[0] == '0' && (v[1] == 'x' || v[1] == 'X');
        long long i = strtoll(v, &end, hex ? 16 : 10);
        if (end && end != v && *end == '\0') {
            *is_float = 0; *iv = i; *fv = (double)i;
            return 1;
        }
        double d = strtod(v, &end);
        if (!hex && end && end != v && *end == '\0' && isfinite(d)) {
            *is_float = 1; *fv = d; *iv = (long long)d;
            return 1;
        }
        return 0;
    }
    if (n->type == AST_UNARY_EXPRESSION && n->value && !strcmp(n->value, "-") && n->child_count == 1) {
        if (!lib_default_number(n->children[0], is_float, iv, fv)) return 0;
        if (!*is_float && *iv == LLONG_MIN) return 0;
        *iv = -*iv; *fv = -*fv;
        return 1;
    }
    if (n->type == AST_BINARY_EXPRESSION && n->value && n->child_count == 2 &&
        n->value[0] && !n->value[1] && strchr("+-*/", n->value[0])) {
        int af = 0, bf = 0;
        long long ai = 0, bi = 0;
        double ad = 0, bd = 0;
        if (!lib_default_number(n->children[0], &af, &ai, &ad) ||
            !lib_default_number(n->children[1], &bf, &bi, &bd))
            return 0;
        char op = n->value[0];
        if (af || bf) {
            double r;
            switch (op) {
                case '+': r = ad + bd; break;
                case '-': r = ad - bd; break;
                case '*': r = ad * bd; break;
                default:  if (bd == 0.0) return 0; r = ad / bd; break;
            }
            if (!isfinite(r)) return 0;
            *is_float = 1; *fv = r; *iv = (long long)r;
            return 1;
        }
        long long r;
        switch (op) {
            case '+': if (__builtin_add_overflow(ai, bi, &r)) return 0; break;
            case '-': if (__builtin_sub_overflow(ai, bi, &r)) return 0; break;
            case '*': if (__builtin_mul_overflow(ai, bi, &r)) return 0; break;
            default:
                if (bi == 0 || (ai == LLONG_MIN && bi == -1)) return 0;
                r = ai / bi;
                break;
        }
        *is_float = 0; *iv = r; *fv = (double)r;
        return 1;
    }
    return 0;
}

/* A parameter's default as Aether source, malloc'd, when it is (or folds
 * to) a literal: a number, a negative one, a bool or a string; arithmetic
 * over number literals, as its value; or `null` for a pointer, a function or
 * an actor reference. NULL for no default, or one an importer could not
 * write (a call, a struct). */
/* #4103: a call default (`arg: Point = point(3.0)`) as Aether source, for
 * the importer's stub to write as the parameter's default: a call to an
 * export of `fn`'s own module, which the stub declares under the name the
 * catalog gives it, or of another module of the package, written by the
 * name of its symbol (`pk_math__vec3_one()`), which the importer spells
 * through an import of that module's stub as it does a struct's, with arguments that are literals (a number, a negative
 * one, a bool, a string, `null`) or such calls themselves. NULL for
 * anything else, which leaves the parameter without a default, as before. */
static int lib_default_call_put(CodeGenerator* gen, ASTNode* fn, ASTNode* e, CgText* b, int depth) {
    if (!e || depth > 8) return 0;
    if (e->type == AST_NULL_LITERAL) { cg_text_put(b, "null"); return 1; }
    if (e->type == AST_UNARY_EXPRESSION && e->value && strcmp(e->value, "-") == 0 &&
        e->child_count == 1 && e->children[0] && e->children[0]->type == AST_LITERAL &&
        e->children[0]->value && e->children[0]->node_type &&
        e->children[0]->node_type->kind != TYPE_STRING && e->children[0]->value[0] != '-') {
        cg_text_put(b, "-");
        cg_text_put(b, e->children[0]->value);
        return 1;
    }
    if (e->type == AST_LITERAL && e->value) {
        Type* t = e->node_type;
        if (t && t->kind == TYPE_STRING) {
            cg_text_put(b, "\"");
            for (const char* p = e->value; *p; p++) {
                char one[2] = { *p, 0 };
                switch (*p) {
                    case '\n': cg_text_put(b, "\\n"); break;
                    case '\t': cg_text_put(b, "\\t"); break;
                    case '\r': cg_text_put(b, "\\r"); break;
                    case '\\': cg_text_put(b, "\\\\"); break;
                    case '"': cg_text_put(b, "\\\""); break;
                    case '$': cg_text_put(b, "\\$"); break;
                    default: cg_text_put(b, one); break;
                }
            }
            cg_text_put(b, "\"");
            return 1;
        }
        if (t && (t->kind == TYPE_INT || t->kind == TYPE_INT64 || t->kind == TYPE_FLOAT ||
                  t->kind == TYPE_LONGDOUBLE || t->kind == TYPE_BOOL)) {
            cg_text_put(b, e->value);
            return 1;
        }
        /* A default's arguments may not have been given a type (none, or
         * TYPE_UNKNOWN): a number
         * or a bool is known by its text. Anything else (a string, whose
         * text alone does not say so) is refused. */
        if (!t || t->kind == TYPE_UNKNOWN) {
            if (!strcmp(e->value, "true") || !strcmp(e->value, "false")) {
                cg_text_put(b, e->value);
                return 1;
            }
            char* end = NULL;
            (void)strtod(e->value, &end);
            if (end && end != e->value && *end == '\0' &&
                strspn(e->value, "0123456789.eExXabcdefABCDEF_+-") == strlen(e->value)) {
                cg_text_put(b, e->value);
                return 1;
            }
        }
        return 0;
    }
    if (e->type != AST_FUNCTION_CALL || !e->value || !gen->program) return 0;
    ASTNode* def = find_function_definition_by_name(gen->program, codegen_normalise_callee(e->value));
    if (!def || def->type != AST_FUNCTION_DEFINITION) return 0;
    const char* alias = NULL, *name = NULL, *module = "";
    const char* falias = NULL, *fname = NULL, *fmodule = "";
    if (!lib_fn_identity(def, &alias, &name, &module) ||
        !lib_fn_identity(fn, &falias, &fname, &fmodule))
        return 0;
    if (strcmp(module, fmodule) == 0) {
        cg_text_put(b, name);
    } else {
        if (!module[0] || !fmodule[0]) return 0;
        cg_text_put(b, alias + strlen("aether_"));
        s_lib_default_across = 1;
    }
    cg_text_put(b, "(");
    for (int i = 0; i < e->child_count; i++) {
        if (i > 0) cg_text_put(b, ", ");
        if (!lib_default_call_put(gen, fn, e->children[i], b, depth + 1)) return 0;
    }
    cg_text_put(b, ")");
    return 1;
}

/* The parameter whose default position `pos` of the export `fn` takes, and
 * its clause (#4262): the one a call in the source is given. */
static ASTNode* lib_default_param_at(CodeGenerator* gen, ASTNode* fn, int pos, ASTNode** owner) {
    const DefClauses* dc = fn_def_clause_set(gen->program, fn);
    return dc ? clause_set_default_param(dc->nodes, dc->count, pos, owner)
              : clause_set_default_param(&fn, 1, pos, owner);
}

static char* lib_param_default_source(CodeGenerator* gen, ASTNode* export_fn, int pos) {
    ASTNode* fn = export_fn;
    ASTNode* param = lib_default_param_at(gen, export_fn, pos, &fn);
    if (!param) return NULL;
    Type* pt = fn_param_type_at(gen, export_fn, pos);
    if (param->children[0]->type == AST_FUNCTION_CALL) {
        CgText cb = {NULL, 0, 0};
        if (lib_default_call_put(gen, fn, param->children[0], &cb, 0)) return cb.s;
        free(cb.s);
        return NULL;
    }
    ASTNode* folded = optimize_constant_folding(
        lib_const_inlined(param->children[0], gen->program, 0));
    char* r = NULL;
    ASTNode* lit = folded;
    int negative = 0;
    if (lit && lit->type == AST_UNARY_EXPRESSION && lit->value && strcmp(lit->value, "-") == 0 &&
        lit->child_count == 1) {
        negative = 1;
        lit = lit->children[0];
    }
    if (lit && lit->type == AST_LITERAL && lit->value) {
        /* The parameter's declared type: the default's own node may not
         * have been given one yet. */
        Type* t = pt ? pt : lit->node_type;
        if (t && t->kind == TYPE_STRING && !negative) {
            CgText b = {NULL, 0, 0};
            cg_text_put(&b, "\"");
            for (const char* p = lit->value; *p; p++) {
                char one[8];
                switch (*p) {
                    case '\n': cg_text_put(&b, "\\n"); break;
                    case '\t': cg_text_put(&b, "\\t"); break;
                    case '\r': cg_text_put(&b, "\\r"); break;
                    case '\\': cg_text_put(&b, "\\\\"); break;
                    case '"': cg_text_put(&b, "\\\""); break;
                    case '$': cg_text_put(&b, "\\$"); break;
                    default:
                        one[0] = *p; one[1] = '\0';
                        cg_text_put(&b, one);
                        break;
                }
            }
            cg_text_put(&b, "\"");
            r = b.s;
        } else if (t && (t->kind == TYPE_INT || t->kind == TYPE_INT64 || t->kind == TYPE_FLOAT ||
                         t->kind == TYPE_LONGDOUBLE || (t->kind == TYPE_BOOL && !negative))) {
            const char* v = lit->value;
            r = (char*)aether_xrealloc(NULL, strlen(v) + 2);
            if (negative && v[0] == '-') strcpy(r, v + 1);
            else if (negative) { r[0] = '-'; strcpy(r + 1, v); }
            else strcpy(r, v);
        }
    }
    if (!r && folded && folded->type == AST_NULL_LITERAL && pt &&
        (pt->kind == TYPE_PTR || pt->kind == TYPE_FUNCTION || pt->kind == TYPE_ACTOR_REF)) {
        r = (char*)aether_xrealloc(NULL, 5);
        strcpy(r, "null");
    }
    /* #4260: an enum's member, by the name the catalog has the enum under:
     * `Color.Green`, the constant it becomes, or its bare name. */
    if (!r && pt && pt->kind == TYPE_ENUM && pt->struct_name) {
        ASTNode* d = param->children[0];
        size_t en = strlen(pt->struct_name);
        const char* m = NULL;
        if (d->type == AST_MEMBER_ACCESS || d->type == AST_IDENTIFIER) m = d->value;
        if (m && strncmp(m, pt->struct_name, en) == 0 && m[en] == '_') m += en + 1;
        if (m) r = strdup(cg_internf("%s.%s", pt->struct_name, m));
    }
    int nf = 0;
    long long ni = 0;
    double nd = 0;
    if (!r && pt && lib_default_number(folded, &nf, &ni, &nd)) {
        char num[64];
        num[0] = '\0';
        if (pt->kind == TYPE_FLOAT || pt->kind == TYPE_LONGDOUBLE) {
            snprintf(num, sizeof(num), "%.17g", nd);
            if (!strpbrk(num, ".eEn")) strcat(num, ".0");   /* a float, as written */
        } else if (!nf && (pt->kind == TYPE_INT64 ||
                           (pt->kind == TYPE_INT && ni >= INT_MIN && ni <= INT_MAX))) {
            snprintf(num, sizeof(num), "%lld", ni);
        }
        if (num[0]) {
            r = (char*)aether_xrealloc(NULL, strlen(num) + 1);
            strcpy(r, num);
        }
    }
    free_ast_node(folded);
    return r;
}

static char* fn_source_signature_string(CodeGenerator* gen, ASTNode* fn) {
    CgText b = {NULL, 0, 0};
    cg_text_put(&b, "(");
    /* The export's signature (lib_fn_signature): its set's, for a function
     * written as several clauses (#2665). A parameter's `@keep` or `@into`
     * is part of it (#3013): the stub a binary import is checked against
     * declares it, so the importer is checked as a source import is. */
    LibSig sig;
    const char* why = NULL;
    lib_fn_signature(gen, fn, &sig, &why);
    int npos = fn_param_count(fn);
    for (int pos = 0; pos < npos; pos++) {
        const char* ts = cg_type_source_sig(fn_param_type_at(gen, fn, pos));
        if (!ts) { free(b.s); lib_sig_free(&sig); return NULL; }
        if (pos > 0) cg_text_put(&b, ", ");
        cg_text_put(&b, sig.names[pos]);
        cg_text_put(&b, ": ");
        cg_text_put(&b, fn_param_mode_at(gen, fn, pos));
        cg_text_put(&b, ts);
        /* A default the importer can write as a literal goes with the
         * parameter (`density: float = 1.0`), so a call that leaves it out
         * reads as it does against the source: Ae3D's
         * physics.box_collider(o, half, m) was refused as 3 arguments of 5. */
        char* dflt = lib_param_default_source(gen, fn, pos);
        if (dflt) {
            cg_text_put(&b, " = ");
            cg_text_put(&b, dflt);
            free(dflt);
        }
    }
    lib_sig_free(&sig);
    Type* result = fn_result_type(gen, fn);
    const char* rt = "void";
    if (result) {
        rt = cg_type_source_sig(result);
        if (!rt) { free(b.s); return NULL; }
    }
    cg_text_put(&b, ") -> ");
    cg_text_put(&b, rt);
    return b.s;
}

/* #3481: the catalog's struct records as aether_lib_strings.h reads them,
 * field `k` of the recorded struct named `name` spelled as its record
 * spells it, so the duty a library names is decided from what `ae` reads. */
typedef struct { ASTNode** structs; int count; } LibCatalogStructs;

static const char* lib_catalog_field_type(const void* ctx, const char* name, size_t len, int k) {
    const LibCatalogStructs* cs = (const LibCatalogStructs*)ctx;
    for (int i = 0; i < cs->count; i++) {
        ASTNode* sd = cs->structs[i];
        if (!sd->value || strlen(sd->value) != len || strncmp(sd->value, name, len) != 0) continue;
        for (int f = 0; f < sd->child_count; f++) {
            ASTNode* fld = sd->children[f];
            if (!fld || fld->type != AST_STRUCT_FIELD || k-- > 0) continue;
            const char* t = cg_type_source(fld->node_type);
            return t ? t : "";
        }
        return NULL;
    }
    return NULL;
}

static void emit_lib_metadata(CodeGenerator* gen, ASTNode* program) {
    if (codegen_obj_scope()) return;   /* as emit_lib_alias_stubs */
    if (!gen || !gen->emit_lib || !program) return;

    /* Collect exportable function definitions in one pass so we can
     * emit `function_count` correctly without seeking back over
     * gen->output. Skip imported / cloned functions (they're static
     * in the artifact and not part of the public surface). */
    int max_fns = program->child_count;
    ASTNode** fns = (ASTNode**)malloc(sizeof(ASTNode*) * (max_fns > 0 ? max_fns : 1));
    int fn_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        ASTNode* fn = child;
        if (child && child->type == AST_EXPORT_STATEMENT && child->child_count > 0) {
            fn = child->children[0];
        }
        if (!fn) continue;
        if (fn->type != AST_FUNCTION_DEFINITION || !fn->value) continue;
        /* The same surface emit_lib_alias_stubs wraps: the entry's own
         * functions minus `_`-suffixed privates, plus a package module's
         * exported functions (#2297). */
        {
            const char* alias_probe = NULL;
            const char* nm = NULL;
            const char* md = NULL;
            if (!lib_fn_identity(fn, &alias_probe, &nm, &md)) continue;
        }
        /* A function written as several clauses is one export, listed
         * once (#2665). @c_callback functions are always eligible: the
         * user opted the bare Aether name into the C ABI directly. Plain
         * functions pass the gate emit_lib_alias_stubs applies, the same
         * function (otherwise the catalog would advertise a c_symbol that
         * doesn't actually exist in the artifact). */
        if (!lib_fn_is_export_head(program, fn)) continue;
        if (!fn_c_callback_def(gen, fn)) {
            LibSig sig;
            const char* why = NULL;
            int ok = lib_fn_signature(gen, fn, &sig, &why);
            lib_sig_free(&sig);
            if (!ok) continue;
        }
        fns[fn_count++] = fn;
    }

    /* --- v3: collect exported module-level scalar/string consts ---
     *
     * Export gate: if the module has an `exports (...)` list, a const is
     * cataloged only when its name appears there; absent any exports list
     * (export-everything modules) all top-level consts are eligible — the
     * same lenient posture the function pass takes. Imported/cloned consts
     * (is_imported) and typed const ARRAYS (annotation "array_const") and
     * mutable globals (annotation "global_var") are never cataloged. */
    const char** export_names = NULL;
    int export_name_count = 0;
    int has_exports_list = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (child && (child->type == AST_LINK_DIRECTIVE ||
                      child->type == AST_SOURCE_DIRECTIVE ||
                      child->type == AST_C_INCLUDE_DIRECTIVE ||
                      child->type == AST_PKG_CONFIG_DIRECTIVE ||
                      child->type == AST_CFLAGS_DIRECTIVE)) {
            continue;  /* consumed by the header/link/source emitters */
        }
        if (child && child->type == AST_EXPORTS_LIST) {
            has_exports_list = 1;
            export_names = (const char**)malloc(
                sizeof(char*) * (child->child_count > 0 ? child->child_count : 1));
            for (int j = 0; j < child->child_count; j++) {
                ASTNode* id = child->children[j];
                if (id && id->value) export_names[export_name_count++] = id->value;
            }
            break;
        }
    }
    /* Gather candidate const decls (name + type both renderable). */
    int max_consts = program->child_count;
    ASTNode** consts = (ASTNode**)malloc(sizeof(ASTNode*) * (max_consts > 0 ? max_consts : 1));
    const char** const_type = (const char**)malloc(sizeof(char*) * (max_consts > 0 ? max_consts : 1));
    int const_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        ASTNode* cd = child;
        if (child && child->type == AST_EXPORT_STATEMENT && child->child_count > 0) {
            cd = child->children[0];
        }
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value) continue;
        if (cd->is_imported) continue;
        if (cd->annotation && (strcmp(cd->annotation, "array_const") == 0 ||
                               strcmp(cd->annotation, "global_var") == 0)) continue;
        if (cd->child_count < 1) continue;
        const char* ts = lib_const_type_string(cd->node_type);
        if (!ts) continue;  /* unsupported const type — skip, no half-record */
        /* A const merged in from an import is the library's only when that
         * module is part of the package (#2297); a std module's consts the
         * library merely uses are not its surface. */
        const char* c_name = NULL;
        const char* c_module = NULL;
        int entry_gate = 0;
        if (!lib_const_identity(cd, &c_name, &c_module, &entry_gate)) continue;
        /* export gate */
        if (entry_gate && has_exports_list) {
            int listed = 0;
            for (int k = 0; k < export_name_count; k++) {
                if (strcmp(export_names[k], const_public_name(cd)) == 0) { listed = 1; break; }
            }
            if (!listed) continue;
        }
        consts[const_count] = cd;
        const_type[const_count] = ts;
        const_count++;
    }

    /* --- v4 (schema 1.3): structs and source signatures (#2297) ---
     * Records: every struct the library defines itself, plus every struct
     * (its own or merged from an import) an exported signature reaches,
     * transitively through fields. A struct that cannot be re-declared is
     * left out with a warning naming why; an export that needs it is then
     * still callable by its display signature, as before. */
    int st_cap = program->child_count > 0 ? program->child_count : 1;
    ASTNode** st_all = (ASTNode**)malloc(sizeof(ASTNode*) * st_cap);
    int st_all_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        /* A package module's structs are the library's own too (#2297). */
        if (d && d->type == AST_STRUCT_DEFINITION && d->value &&
            (!d->is_imported || module_lib_package_module_of(d)))
            lib_struct_collect(program, d->value, st_all, &st_all_count, st_cap);
    }
    for (int i = 0; i < fn_count; i++) {
        ASTNode* fn = fns[i];
        for (int pos = 0; pos < fn_param_count(fn); pos++)
            lib_struct_collect_type(program, fn_param_type_at(gen, fn, pos),
                                    st_all, &st_all_count, st_cap);
        lib_struct_collect_type(program, fn_result_type(gen, fn), st_all, &st_all_count, st_cap);
    }
    ASTNode** structs = (ASTNode**)malloc(sizeof(ASTNode*) * st_cap);
    int struct_count = 0;
    for (int i = 0; i < st_all_count; i++) {
        const char* why = NULL;
        if (lib_struct_recordable(st_all[i], &why)) {
            structs[struct_count++] = st_all[i];
        } else {
            const char* msg = "";
            msg = aether_internf(
                     "struct '%s' is left out of the --emit=lib catalog: %s",
                     st_all[i]->value, why);
            AetherError w = {NULL, NULL, st_all[i]->line, st_all[i]->column, msg,
                             "an importer of the binary library cannot declare this struct; "
                             "use it through `ptr` across the library boundary",
                             NULL, AETHER_ERR_NONE};
            aether_warning_report(&w);
        }
    }
    free(st_all);
    /* #4260 (schema 1.18): the enums the exports' signatures and the
     * recorded structs' fields name, which the importer must declare; then
     * the library's others, whose members its program may use. */
    LibEnums enums = { NULL, 0, 0 };
    for (int i = 0; i < fn_count; i++) {
        for (int pos = 0; pos < fn_param_count(fns[i]); pos++)
            lib_enum_collect(program, fn_param_type_at(gen, fns[i], pos), &enums);
        lib_enum_collect(program, fn_result_type(gen, fns[i]), &enums);
    }
    int enums_in_sigs = enums.count;
    for (int i = 0; i < struct_count; i++)
        for (int k = 0; k < structs[i]->child_count; k++)
            if (structs[i]->children[k]) lib_enum_collect(program, structs[i]->children[k]->node_type, &enums);
    int enums_needed = enums.count;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        const char* en_name = NULL;
        if (d && d->type == AST_ENUM_DEFINITION && d->value &&
            (!d->is_imported || (module_enum_owner(d->value, &en_name) &&
                                 module_lib_package_module_of(d))))
            lib_enum_add(program, d->value, &enums);
    }
    /* Source signatures, parallel to fns[]. Emitted only when the artifact
     * has struct records or some export's source spelling differs from its
     * display signature (a typed pointer, a struct, a function pointer, a
     * parameter's `@keep` or `@into`, #3013), so an artifact with none of
     * them stays byte-identical to schema 1.2. */
    /* #4101, #4102 (schema 1.14): the distinct types the library declares
     * and exports, recorded by name, base and module, so its importer
     * declares them and the source signatures below can name them. One of
     * another module (std.quote's Tree) is not the library's to declare;
     * `type X = owned ptr drop f` is left out, its drop being more than a
     * declaration. */
    int dt_cap = program->child_count + 1;
    const char** dt_names = (const char**)calloc((size_t)dt_cap, sizeof(char*));
    const char** dt_bases = (const char**)calloc((size_t)dt_cap, sizeof(char*));
    const char** dt_modules = (const char**)calloc((size_t)dt_cap, sizeof(char*));
    int dt_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        if (!d || d->type != AST_DISTINCT_TYPE_DEF || !d->value || !d->node_type) continue;
        if (d->annotation && d->annotation[0]) continue;
        const char* dmod = "";
        AetherModule* pm = module_lib_package_module_of(d);
        if (pm) {
            if (!lib_pkg_exports(pm, d->value)) continue;
            dmod = pm->name;
        } else {
            size_t n = strlen(d->value);
            if (d->is_imported || n == 0 || d->value[n - 1] == '_') continue;
        }
        const char* base = cg_type_source(d->node_type);
        if (!base) continue;
        int dup = 0;
        for (int k = 0; k < dt_count && !dup; k++) dup = strcmp(dt_names[k], d->value) == 0;
        if (dup) continue;
        dt_names[dt_count] = d->value;
        dt_bases[dt_count] = base;
        dt_modules[dt_count] = dmod;
        dt_count++;
    }
    s_lib_distinct_names = dt_names;
    s_lib_distinct_count = dt_count;
    s_lib_distinct_named = 0;
    s_lib_default_across = 0;
    /* A struct's field keeps the name of a distinct type the library
     * exports, so the importer holds a `vec4` in it and reads one back. */
    for (int i = 0; i < struct_count; i++)
        for (int k = 0; k < structs[i]->child_count; k++)
            if (structs[i]->children[k] && structs[i]->children[k]->type == AST_STRUCT_FIELD)
                (void)cg_type_source_sig(structs[i]->children[k]->node_type);
    int fields_distinct = s_lib_distinct_named;
    /* #4097 (schema 1.15): the modules outside the package whose state (a
     * module `var`) the library compiled in. A program that compiles one
     * of them too has a second copy of that state, which its importer
     * warns of. std's are left out: the warning is for a program's own
     * dependencies, not for what every library carries. */
    int em_cap = program->child_count + 1;
    const char** em_mods = (const char**)calloc((size_t)em_cap, sizeof(char*));
    int em_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* g = program->children[i];
        if (g && g->type == AST_EXPORT_STATEMENT && g->child_count > 0) g = g->children[0];
        if (!g || g->type != AST_CONST_DECLARATION || !g->annotation ||
            strcmp(g->annotation, "global_var") != 0 || !g->source_file) continue;
        AetherModule* gm = module_find_by_file(g->source_file);
        if (!gm || !gm->name || module_in_lib_package(gm) || strncmp(gm->name, "std.", 4) == 0)
            continue;
        int dup = 0;
        for (int k = 0; k < em_count && !dup; k++) dup = strcmp(em_mods[k], gm->name) == 0;
        if (!dup) em_mods[em_count++] = gm->name;
    }
    /* #4138 (schema 1.16): each exported @quotable function's lowered
     * tree, with every @quotable helper it reaches, so a program that
     * quotes a call to it through the binary package builds the tree a
     * source build does. NULL for a function that is not @quotable. */
    char** qtrees = (char**)calloc((size_t)(fn_count > 0 ? fn_count : 1), sizeof(char*));
    int qtree_count = 0;
    for (int i = 0; i < fn_count; i++) {
        qtrees[i] = quote_export_tree(fns[i]);
        if (qtrees[i]) qtree_count++;
    }
    char** src_sigs = (char**)calloc((size_t)(fn_count > 0 ? fn_count : 1), sizeof(char*));
    int src_sig_needed = struct_count > 0 || enums_in_sigs > 0;
    for (int i = 0; i < fn_count; i++) {
        src_sigs[i] = fn_source_signature_string(gen, fns[i]);
        if (!src_sig_needed && src_sigs[i]) {
            ASTNode* fn = fns[i];
            Type* rt = fn_result_type(gen, fn);
            if (rt && ((rt->kind == TYPE_PTR && rt->element_type) || rt->kind == TYPE_STRUCT ||
                       rt->kind == TYPE_FUNCTION || rt->kind == TYPE_TUPLE ||
                       rt->kind == TYPE_ARRAY))   /* #4158, #4258 */
                src_sig_needed = 1;
            for (int pos = 0; pos < fn_param_count(fn) && !src_sig_needed; pos++) {
                Type* t = fn_param_type_at(gen, fn, pos);
                if (t && ((t->kind == TYPE_PTR && t->element_type) ||
                          t->kind == TYPE_STRUCT || t->kind == TYPE_FUNCTION ||
                          t->kind == TYPE_ARRAY))   /* #4100, #4247 */
                    src_sig_needed = 1;
                if (fn_param_mode_at(gen, fn, pos)[0]) src_sig_needed = 1;
                /* A default only the source signature carries. */
                if (lib_default_param_at(gen, fn, pos, NULL)) src_sig_needed = 1;
            }
        }
    }
    /* A distinct type named only in the source spelling (#4101, #4102). */
    int distinct_named = s_lib_distinct_named;
    if (distinct_named) src_sig_needed = 1;

    fprintf(gen->output,
        "\n/* --- aether_lib_meta() symbol catalog (issue #403) --- */\n");
    fprintf(gen->output, "#include <stddef.h>\n");
    /* Re-declare the schema layout-compatibly. The header that
     * defines AetherLibMeta in runtime/aether_lib_meta.h doesn't
     * have to be on the include path of every aetherc-emitted .c
     * file — emit a layout-equivalent definition under different
     * tag names and cast at the boundary, same trick
     * emit_describe_c uses. */
    fprintf(gen->output,
        "struct _AetherLibFn { const char* aether_name; const char* c_symbol;\n"
        "    const char* signature; const char* source_file; int source_line; };\n");
    fprintf(gen->output,
        "struct _AetherLibCap { const char* name; const char* type; };\n");
    fprintf(gen->output,
        "struct _AetherLibClosure { const char* name; const char* role;\n"
        "    const char* enclosing_export; const char* signature;\n"
        "    int capture_count; const struct _AetherLibCap* captures;\n"
        "    const char* source_file; int source_line; };\n");
    fprintf(gen->output,
        "struct _AetherLibConst { const char* name; const char* type;\n"
        "    const char* value; };\n");
    fprintf(gen->output,
        "struct _AetherLibField { const char* name; const char* type;\n"
        "    const char* flags; };\n");
    fprintf(gen->output,
        "struct _AetherLibStruct { const char* name; const char* kind;\n"
        "    int field_count; const struct _AetherLibField* fields;\n"
        "    const char* source_file; int source_line; };\n");
    fprintf(gen->output,
        "struct _AetherLibMeta { const char* schema_version; const char* aether_version;\n"
        "    const char* primary_source; int function_count;\n"
        "    const struct _AetherLibFn* functions;\n"
        "    int closure_count; const struct _AetherLibClosure* closures;\n"
        "    int constant_count; const struct _AetherLibConst* constants;\n"
        "    int struct_count; const struct _AetherLibStruct* structs;\n"
        "    const char* const* source_signatures;\n"
        "    const char* const* function_modules;\n"
        "    const char* const* constant_modules;\n"
        "    const char* runtime;\n"
        "    const char* const* closure_modules;\n"
        "    int actors;\n"
        "    const unsigned char* closure_config_unused;\n"
        "    const char* string_release;\n"
        "    const char* outcome;\n"
        "    int host_abi; const char* runtime_abi; const char* requires;\n"
        "    const char* const* struct_modules; const char* const* struct_names;\n"
        "    const char* const* closure_factories;\n"
        "    int distinct_count; const char* const* distinct_names;\n"
        "    const char* const* distinct_bases; const char* const* distinct_modules;\n"
        "    int embedded_count; const char* const* embedded_modules;\n"
        "    const char* const* quote_trees;\n"
        "    int enum_count; const char* const* enum_names;\n"
        "    const char* const* enum_modules; const char* const* enum_source_names;\n"
        "    const char* const* enum_members; const void* plain; };\n\n");

    fprintf(gen->output,
        "static const struct _AetherLibFn _aether_lib_fns[] = {\n");
    for (int i = 0; i < fn_count; i++) {
        ASTNode* fn = fns[i];
        const char* pkg_alias = "";
        const char* pub_name = fn->value;
        const char* pub_module = "";
        lib_fn_identity(fn, &pkg_alias, &pub_name, &pub_module);
        fprintf(gen->output, "    { ");
        emit_lib_metadata_c_string_literal(gen->output, pub_name);
        fprintf(gen->output, ", ");
        /* C symbol resolution:
         *   * @c_callback functions are exported with their bare
         *     Aether name (no mangling); the @c_callback annotation
         *     opts the symbol into the public surface directly.
         *   * Plain functions get the `aether_<name>` alias from
         *     emit_lib_alias_stubs. The user's bare name is also
         *     emitted but is not the canonical FFI surface.
         * Consumers `dlsym(handle, c_symbol)` should always return
         * a callable pointer regardless of which path the function
         * took. */
        /* A clause set's symbol is its first annotated clause's (#2664). */
        ASTNode* cb_def = fn_c_callback_def(gen, fn);
        const char* cb_sym = cb_def ? c_callback_symbol(cb_def) : NULL;
        const char* c_sym = cb_sym ? cb_sym : pkg_alias;
        emit_lib_metadata_c_string_literal(gen->output, c_sym);
        fprintf(gen->output, ", \"");
        /* Signature directly into the C-string literal — characters
         * are all safe ASCII (parens, comma, arrow, alphanumerics). */
        emit_lib_metadata_signature_for(gen, gen->output, fn);
        fprintf(gen->output, "\", ");
        emit_lib_metadata_c_string_literal(gen->output,
            fn->source_file ? codegen_output_path(fn->source_file) : "");
        fprintf(gen->output, ", %d },\n", fn->line);
    }
    fprintf(gen->output, "};\n\n");

    /* --- v2 closure-context records (schema 1.1) ---
     *
     * The closure surface reachable from the exported functions, so a
     * downstream Aether consumer can reconstruct a closure-with-context
     * builder DSL at full fidelity. Three sources, in this order:
     *
     *   1. builder      — an export declared `builder`. Call it with
     *                     a trailing block. (A `_ctx: ptr` setter is
     *                     not one: it is in the function table.)
     *   2. param        — a closure-typed (`fn`) parameter of an export.
     *   3. literal      — a hoisted closure literal in an export's body
     *                     (gen->closures[] whose parent_func is one of
     *                     the exports), with its captured variables.
     *
     * Each capture array is emitted first (named _aether_lib_caps_N) so
     * the closure array can point at it; everything is `static const`
     * in .rodata, no allocation, same contract as the function table. */
    int clo_count = 0;
    /* Closure-record candidate set: every top-level, non-imported,
     * non-trailing-underscore function definition (and `builder`-keyword
     * function) — WITHOUT the ABI-param gate fns[] applies. The closure
     * surface (fn-typed params, builders) is exactly what the
     * flattened ABI drops, so it rides on functions fns[] excludes; their
     * bare symbols still have external linkage for an Aether consumer. */
    int cfn_cap = program->child_count > 0 ? program->child_count : 1;
    ASTNode** cfns = (ASTNode**)malloc(sizeof(ASTNode*) * cfn_cap);
    int cfn_count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        ASTNode* fn = child;
        if (child && child->type == AST_EXPORT_STATEMENT && child->child_count > 0) {
            fn = child->children[0];
        }
        if (!fn || !fn->value) continue;
        if (fn->type != AST_FUNCTION_DEFINITION && fn->type != AST_BUILDER_FUNCTION) continue;
        if (fn->is_imported) {
            /* #2349: a package module's exported builder (its wrapper is
             * emitted by emit_lib_alias_stubs). */
            AetherModule* pm = (fn->type == AST_BUILDER_FUNCTION)
                               ? module_lib_package_module_of(fn) : NULL;
            if (!pm || !lib_pkg_exports(pm, lib_pkg_base_name(pm, fn->value))) continue;
        } else {
            size_t nlen = strlen(fn->value);
            if (nlen > 0 && fn->value[nlen - 1] == '_') continue;
        }
        cfns[cfn_count++] = fn;
    }
    /* Bookkeeping sized to: 1 builder slot + every param per candidate,
     * plus one per discovered closure literal. */
    int max_records = gen->closure_count + 1;
    for (int i = 0; i < cfn_count; i++) max_records += 1 + cfns[i]->child_count;
    int* lit_ci      = (int*)malloc(sizeof(int) * max_records);   /* gen->closures index, or -1 */
    int* cap_arr_id  = (int*)malloc(sizeof(int) * max_records);   /* _aether_lib_caps_N id, or -1 */
    const char** rec_name = (const char**)malloc(sizeof(char*) * max_records);
    const char** rec_role = (const char**)malloc(sizeof(char*) * max_records);
    const char** rec_encl = (const char**)malloc(sizeof(char*) * max_records);
    char**       rec_sig  = (char**)malloc(sizeof(char*) * max_records);
    const char** rec_src  = (const char**)malloc(sizeof(char*) * max_records);
    int*         rec_line = (int*)malloc(sizeof(int) * max_records);
    ASTNode**    rec_fn   = (ASTNode**)malloc(sizeof(ASTNode*) * max_records);  /* builder's own fn */
    const char** rec_mod  = (const char**)malloc(sizeof(char*) * max_records);  /* #2349 module, or "" */
    ASTNode**    rec_owner = (ASTNode**)calloc((size_t)max_records, sizeof(ASTNode*));  /* a literal's function */

    int cap_arr_next = 0;
    /* 1 + 2: per candidate, builder flag then closure-typed params. */
    for (int i = 0; i < cfn_count; i++) {
        ASTNode* fn = cfns[i];
        AetherModule* pm = fn->is_imported ? module_lib_package_module_of(fn) : NULL;
        if (pm) {
            /* #2349: a package builder, named by its bare name and its
             * module; the symbol is aether_<module>__<name>. */
            const char* base = lib_pkg_base_name(pm, fn->value);
            lit_ci[clo_count] = -1; cap_arr_id[clo_count] = -1;
            rec_name[clo_count] = base;
            rec_role[clo_count] = "builder";
            rec_encl[clo_count] = base;
            rec_sig[clo_count]  = NULL;
            rec_src[clo_count]  = fn->source_file ? fn->source_file : "";
            rec_line[clo_count] = fn->line;
            rec_fn[clo_count]   = fn;
            rec_mod[clo_count]  = pm->name;
            clo_count++;
            continue;
        }
        /* A function written as several clauses is one export: its
         * builder and parameter records once, from its first clause, with
         * its set's parameter types (#2665); every clause still encloses
         * its own closure literals (3). */
        if (!lib_fn_is_export_head(program, fn)) continue;
        /* Only a `builder` is a builder: it takes the trailing block and is
         * exported with its config as the last argument. A plain function
         * whose first parameter is `_ctx: ptr` (a setter its callers' blocks
         * inject the context into) is an ordinary export in the function
         * table, which the stub declares as an extern. Recorded here too,
         * the stub also declared a builder of that name (E0200), whose
         * forwarder passed a config argument the function does not take. */
        if (fn->type == AST_BUILDER_FUNCTION || is_builder_func_reg(gen, fn->value)) {
            lit_ci[clo_count] = -1; cap_arr_id[clo_count] = -1;
            rec_name[clo_count] = fn->value;
            rec_role[clo_count] = "builder";
            rec_encl[clo_count] = fn->value;
            rec_sig[clo_count]  = NULL;   /* render the fn's own signature inline below */
            rec_src[clo_count]  = fn->source_file ? fn->source_file : "";
            rec_line[clo_count] = fn->line;
            rec_fn[clo_count]   = fn;
            rec_mod[clo_count]  = "";
            clo_count++;
        }
        LibSig psig;
        const char* pwhy = NULL;
        lib_fn_signature(gen, fn, &psig, &pwhy);
        for (int p = 0; p < fn_param_count(fn); p++) {
            Type* pt = fn_param_type_at(gen, fn, p);
            if (pt && pt->kind == TYPE_FUNCTION) {
                lit_ci[clo_count] = -1; cap_arr_id[clo_count] = -1;
                rec_name[clo_count] = psig.names[p];
                rec_role[clo_count] = "param";
                rec_encl[clo_count] = fn->value;
                rec_sig[clo_count]  = strdup(type_to_string(pt));
                rec_src[clo_count]  = fn->source_file ? fn->source_file : "";
                rec_line[clo_count] = fn->line;
                rec_fn[clo_count]   = NULL;
                rec_mod[clo_count]  = "";
                clo_count++;
            }
        }
        lib_sig_free(&psig);
    }
    /* 3: hoisted closure literals whose parent function is an export. */
    for (int ci = 0; ci < gen->closure_count; ci++) {
        const char* pf = gen->closures[ci].parent_func;
        if (!pf) continue;
        ASTNode* owner = NULL;
        for (int i = 0; i < cfn_count; i++) {
            /* A clause of a set is its closures' scope (#2644). */
            if (cfns[i]->value && strcmp(fn_scope_name(gen->program, cfns[i]), pf) == 0) {
                owner = cfns[i];
                break;
            }
        }
        if (!owner) continue;   /* parent is main / synthetic / non-exported */
        ASTNode* cnode = gen->closures[ci].closure_node;
        int cap_n = gen->closures[ci].capture_count;
        int this_cap_arr = -1;
        if (cap_n > 0) {
            this_cap_arr = cap_arr_next++;
            fprintf(gen->output,
                "static const struct _AetherLibCap _aether_lib_caps_%d[] = {\n",
                this_cap_arr);
            for (int k = 0; k < cap_n; k++) {
                const char* cap_name = gen->closures[ci].captures[k];
                Type* ct = find_var_type_in_function(owner, cap_name);
                fprintf(gen->output, "    { ");
                emit_lib_metadata_c_string_literal(gen->output, cap_name ? cap_name : "");
                fprintf(gen->output, ", ");
                emit_lib_metadata_c_string_literal(gen->output, ct ? type_to_string(ct) : "ptr");
                fprintf(gen->output, " },\n");
            }
            fprintf(gen->output, "};\n");
        }
        lit_ci[clo_count]    = ci;
        cap_arr_id[clo_count] = this_cap_arr;
        rec_name[clo_count]  = "";   /* hoisted closures are anonymous at source level */
        rec_role[clo_count]  = "literal";
        rec_encl[clo_count]  = owner->value;
        rec_sig[clo_count]   = cnode ? render_closure_sig_ast(cnode) : NULL;
        rec_src[clo_count]   = (cnode && cnode->source_file) ? cnode->source_file
                                 : (owner->source_file ? owner->source_file : "");
        rec_line[clo_count]  = (cnode && cnode->line) ? cnode->line : owner->line;
        rec_fn[clo_count]    = NULL;
        rec_mod[clo_count]   = "";
        rec_owner[clo_count] = owner;
        {
            /* A literal inside a package builder belongs to its module and
             * is named by the builder's bare name (#2349). */
            AetherModule* om = owner->is_imported ? module_lib_package_module_of(owner) : NULL;
            if (om) {
                rec_encl[clo_count] = lib_pkg_base_name(om, owner->value);
                rec_mod[clo_count]  = om->name;
            }
        }
        clo_count++;
    }

    if (clo_count > 0) {
        fprintf(gen->output,
            "\nstatic const struct _AetherLibClosure _aether_lib_closures[] = {\n");
        for (int r = 0; r < clo_count; r++) {
            fprintf(gen->output, "    { ");
            emit_lib_metadata_c_string_literal(gen->output, rec_name[r]);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output, rec_role[r]);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output, rec_encl[r]);
            fprintf(gen->output, ", ");
            if (rec_sig[r]) {
                emit_lib_metadata_c_string_literal(gen->output, rec_sig[r]);
            } else if (lit_ci[r] == -1 && strcmp(rec_role[r], "builder") == 0) {
                /* Builder: render the export's own signature now (the
                 * static type_to_string buffer is safe at point of use). */
                ASTNode* bf = rec_fn[r];
                for (int i = 0; !bf && i < cfn_count; i++) {
                    if (cfns[i]->value && strcmp(cfns[i]->value, rec_encl[r]) == 0) { bf = cfns[i]; break; }
                }
                fputc('"', gen->output);
                if (bf) emit_lib_metadata_signature_for(gen, gen->output, bf);
                fputc('"', gen->output);
            } else {
                fputs("\"\"", gen->output);
            }
            int cap_n = (lit_ci[r] >= 0) ? gen->closures[lit_ci[r]].capture_count : 0;
            fprintf(gen->output, ", %d, ", cap_n);
            if (cap_arr_id[r] >= 0) {
                fprintf(gen->output, "_aether_lib_caps_%d", cap_arr_id[r]);
            } else {
                fputs("NULL", gen->output);
            }
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output, codegen_output_path(rec_src[r]));
            fprintf(gen->output, ", %d },\n", rec_line[r]);
        }
        fprintf(gen->output, "};\n\n");
    }

    /* --- v3 constant records (schema 1.2) --- */
    if (const_count > 0) {
        fprintf(gen->output,
            "\nstatic const struct _AetherLibConst _aether_lib_consts[] = {\n");
        for (int i = 0; i < const_count; i++) {
            ASTNode* cd = consts[i];
            const char* c_name = const_public_name(cd);
            const char* c_module = "";
            int entry_gate = 0;
            lib_const_identity(cd, &c_name, &c_module, &entry_gate);
            fprintf(gen->output, "    { ");
            emit_lib_metadata_c_string_literal(gen->output, c_name);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output, const_type[i]);
            fprintf(gen->output, ", ");
            /* "" when the initializer folds to no literal
             * (lib_const_value_text): never a malformed record. */
            char* value = lib_const_value_text(program, cd->children[0], cd->node_type);
            emit_lib_metadata_c_string_literal(gen->output, value);
            free(value);
            fprintf(gen->output, " },\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* --- v4 struct records and source signatures (schema 1.3) --- */
    for (int i = 0; i < struct_count; i++) {
        ASTNode* sd = structs[i];
        fprintf(gen->output,
            "static const struct _AetherLibField _aether_lib_fields_%d[] = {\n", i);
        int nf = 0;
        for (int f = 0; f < sd->child_count; f++) {
            ASTNode* fld = sd->children[f];
            if (!fld || fld->type != AST_STRUCT_FIELD) continue;
            const char* tbuf = cg_type_source_sig(fld->node_type);
            if (!tbuf) tbuf = "";
            fprintf(gen->output, "    { ");
            emit_lib_metadata_c_string_literal(gen->output, fld->value);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output, tbuf);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output,
                (fld->annotation && strcmp(fld->annotation, "using") == 0) ? "using" : "");
            fprintf(gen->output, " },\n");
            nf++;
        }
        /* An empty struct still needs an initialiser element in C. */
        if (nf == 0) fprintf(gen->output, "    { \"\", \"\", \"\" },\n");
        fprintf(gen->output, "};\n");
    }
    if (struct_count > 0) {
        fprintf(gen->output,
            "static const struct _AetherLibStruct _aether_lib_structs[] = {\n");
        for (int i = 0; i < struct_count; i++) {
            ASTNode* sd = structs[i];
            int nf = 0;
            for (int f = 0; f < sd->child_count; f++)
                if (sd->children[f] && sd->children[f]->type == AST_STRUCT_FIELD) nf++;
            fprintf(gen->output, "    { ");
            emit_lib_metadata_c_string_literal(gen->output, sd->value);
            fprintf(gen->output, ", ");
            emit_lib_metadata_c_string_literal(gen->output,
                sd->annotation ? sd->annotation : "");
            fprintf(gen->output, ", %d, _aether_lib_fields_%d, ", nf, i);
            emit_lib_metadata_c_string_literal(gen->output,
                sd->source_file ? codegen_output_path(sd->source_file) : "");
            fprintf(gen->output, ", %d },\n", sd->line);
        }
        fprintf(gen->output, "};\n\n");
    }
    if (src_sig_needed && fn_count > 0) {
        fprintf(gen->output,
            "static const char* const _aether_lib_src_sigs[] = {\n");
        for (int i = 0; i < fn_count; i++) {
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, src_sigs[i] ? src_sigs[i] : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* --- v5 module tables (schema 1.4, #2297): in a package library each
     * function and constant belongs to a module; parallel to the function
     * and constant tables, "" for the entry's own. */
    int pkg_lib = module_lib_package() != NULL;
    if (pkg_lib && fn_count > 0) {
        fprintf(gen->output, "static const char* const _aether_lib_fn_modules[] = {\n");
        for (int i = 0; i < fn_count; i++) {
            const char* a = NULL;
            const char* nm = NULL;
            const char* md = "";
            lib_fn_identity(fns[i], &a, &nm, &md);
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, md ? md : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }
    if (pkg_lib && const_count > 0) {
        fprintf(gen->output, "static const char* const _aether_lib_const_modules[] = {\n");
        for (int i = 0; i < const_count; i++) {
            const char* nm = NULL;
            const char* md = "";
            int eg = 0;
            lib_const_identity(consts[i], &nm, &md, &eg);
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, md ? md : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }
    /* #2349: in a package library each closure record belongs to a module
     * too (a package builder's wrapper is aether_<module>__<name>);
     * parallel to the closure table, "" for the entry's own. */
    if (pkg_lib && clo_count > 0) {
        fprintf(gen->output, "static const char* const _aether_lib_closure_modules[] = {\n");
        for (int r = 0; r < clo_count; r++) {
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, rec_mod[r] ? rec_mod[r] : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* Pull the primary source path off the first non-imported fn —
     * approximation of "the .ae the user passed to aetherc". The
     * artifact may bundle multiple sources (concat-ae); naming the
     * first one is the simplest stable convention. */
    /* #2860: parallel to the closure table, 1 for a builder that never
     * names its config, so a program importing the library keeps the
     * config on its own runtime. */
    int config_unused_any = 0;
    for (int r = 0; r < clo_count; r++)
        if (strcmp(rec_role[r], "builder") == 0 && builder_never_uses_config(rec_fn[r]))
            config_unused_any = 1;
    if (config_unused_any) {
        fprintf(gen->output, "static const unsigned char _aether_lib_closure_config_unused[] = {");
        for (int r = 0; r < clo_count; r++)
            fprintf(gen->output, "%s%d", r ? ", " : " ",
                    strcmp(rec_role[r], "builder") == 0 && builder_never_uses_config(rec_fn[r]));
        fprintf(gen->output, " };\n\n");
    }

    /* Schema 1.13: parallel to the closure table, the factory a builder
     * declared `with <factory>` makes its config with, "" for the default
     * map. An importer's call makes the builder's config with it, as the
     * program's own call does from source; given a map instead, the block's
     * calls read it as the factory's object. */
    int factories_any = 0;
    for (int r = 0; r < clo_count; r++)
        if (strcmp(rec_role[r], "builder") == 0 && lib_builder_factory(gen, rec_fn[r]))
            factories_any = 1;
    if (factories_any) {
        fprintf(gen->output, "static const char* const _aether_lib_closure_factories[] = {\n");
        for (int r = 0; r < clo_count; r++) {
            const char* f = strcmp(rec_role[r], "builder") == 0
                            ? lib_builder_factory(gen, rec_fn[r]) : NULL;
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, f ? f : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* #4101 (schema 1.14): the distinct type records. */
    if (dt_count > 0) {
        const char* const* cols[3] = { dt_names, dt_bases, dt_modules };
        const char* col_names[3] = { "names", "bases", "modules" };
        for (int c = 0; c < 3; c++) {
            fprintf(gen->output, "static const char* const _aether_lib_distinct_%s[] = {\n",
                    col_names[c]);
            for (int k = 0; k < dt_count; k++) {
                fprintf(gen->output, "    ");
                emit_lib_metadata_c_string_literal(gen->output, cols[c][k]);
                fprintf(gen->output, ",\n");
            }
            fprintf(gen->output, "};\n");
        }
        fprintf(gen->output, "\n");
    }

    /* #4097 (schema 1.15): the modules whose state the library compiled in. */
    if (em_count > 0) {
        fprintf(gen->output, "static const char* const _aether_lib_embedded_modules[] = {\n");
        for (int k = 0; k < em_count; k++) {
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, em_mods[k]);
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* #4138 (schema 1.16): parallel to _aether_lib_fns. */
    if (qtree_count > 0) {
        fprintf(gen->output, "static const char* const _aether_lib_quote_trees[] = {\n");
        for (int i = 0; i < fn_count; i++) {
            fprintf(gen->output, "    ");
            if (qtrees[i]) emit_lib_metadata_c_string_literal(gen->output, qtrees[i]);
            else fputs("NULL", gen->output);
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }

    /* #4260 (schema 1.18): the enum records. */
    for (int c = 0; c < 4 && enums.count > 0; c++) {
        static const char* const col_names[4] = { "names", "modules", "source_names", "members" };
        fprintf(gen->output, "static const char* const _aether_lib_enum_%s[] = {\n", col_names[c]);
        for (int k = 0; k < enums.count; k++) {
            const LibEnum* e = &enums.v[k];
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, c == 0 ? e->cname : c == 1 ? e->module
                                                            : c == 2 ? e->name : e->members);
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n%s", c == 3 ? "\n" : "");
    }

    const char* primary_src = "";
    for (int i = 0; i < fn_count; i++) {
        if (fns[i]->source_file) { primary_src = fns[i]->source_file; break; }
    }
    /* const-only modules (no exported functions) still want a source path. */
    if (!primary_src[0]) {
        for (int i = 0; i < const_count; i++) {
            if (consts[i]->source_file) { primary_src = consts[i]->source_file; break; }
        }
    }
    primary_src = codegen_output_path(primary_src);   /* #3890 */
    /* Schema 1.12: in a package library each struct of one of its modules
     * is named by the module's path (ae3d_core__Model, module_qualified_cname),
     * so its record says which module it is declared in and under what
     * name; parallel to the struct table, "" for a struct of no package
     * module, which an importer declares by its record's name as before. */
    int struct_modules = 0;
    for (int i = 0; pkg_lib && i < struct_count; i++) {
        const char* owner = module_struct_owner(structs[i]->value);
        if (owner && strcmp(ast_struct_source_name(structs[i]->value), structs[i]->value) != 0)
            struct_modules = 1;
    }
    if (struct_modules) {
        fprintf(gen->output, "static const char* const _aether_lib_struct_modules[] = {\n");
        for (int i = 0; i < struct_count; i++) {
            const char* owner = module_struct_owner(structs[i]->value);
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output, owner ? owner : "");
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n");
        fprintf(gen->output, "static const char* const _aether_lib_struct_names[] = {\n");
        for (int i = 0; i < struct_count; i++) {
            fprintf(gen->output, "    ");
            emit_lib_metadata_c_string_literal(gen->output,
                ast_struct_source_name(structs[i]->value));
            fprintf(gen->output, ",\n");
        }
        fprintf(gen->output, "};\n\n");
    }
    /* The schema was the highest feature level present ("1.0" functions,
     * "1.1" closures, "1.2" constants, "1.3" structs or source signatures,
     * "1.4" a package, "1.5" the shared runtime, "1.6" package builders,
     * "1.7" actors, "1.8" a builder that never uses its config, "1.9" a
     * returned string, "1.10" the outcome accessor, #2956). Every library
     * now has the last slots, `host_abi`, `runtime_abi` and `requires`
     * (#2957), so every catalog is "1.11". The trailing slots are always
     * written (the struct always has them); older readers stop at the
     * count/pointer they know. */
    int strings_returned = 0;
    for (int i = 0; i < fn_count && !strings_returned; i++) {
        LibSig rs = {0};
        const char* rwhy = NULL;
        if (lib_fn_signature(gen, fns[i], &rs, &rwhy) && rs.result &&
            rs.result->kind == TYPE_STRING) strings_returned = 1;
        lib_sig_free(&rs);
    }
    for (int r = 0; r < clo_count && !strings_returned; r++) {
        LibSig rs = {0};
        const char* rwhy = NULL;
        if (strcmp(rec_role[r], "builder") == 0 && rec_fn[r] &&
            lib_fn_signature(gen, rec_fn[r], &rs, &rwhy) && rs.result &&
            rs.result->kind == TYPE_STRING) strings_returned = 1;
        lib_sig_free(&rs);
    }
    int lib_runs_actors = gen->actor_count > 0 || gen->lib_actors;
    /* #3481: on ELF `ae` links a library with a runtime of its own
     * -Bsymbolic, so it keeps that runtime there too. What needs one runtime
     * has to meet an importer that knows: what `ae` refuses to import (a
     * value holding strings across the library's edge, a builder that uses
     * the config the program makes; ae_refuse_split_ownership, read here
     * from the same catalog spellings through aether_lib_strings.h) and
     * actors the program's exit cannot drain (warned of). An importer of
     * 0.860.0 to 0.864.0 took the copies on ELF as merged and let them pass,
     * one runtime then releasing the other's strings; naming the duty makes
     * it refuse the library instead. Named for ELF only (below): elsewhere
     * those importers kept the copies apart and refuse or warn themselves. */
    int needs_own_runtime = 0;
    if (!gen->lib_shared_runtime) {
        if (lib_runs_actors) needs_own_runtime = 1;
        LibCatalogStructs cs = { structs, struct_count };
        char oty[200];
        for (int i = 0; i < fn_count && !needs_own_runtime; i++) {
            /* The signature `ae` reads: the source one when the catalog
             * carries them, the display one otherwise. */
            char* disp = src_sig_needed ? NULL : fn_signature_string(gen, fns[i]);
            const char* sig = disp ? disp : (src_sigs[i] ? src_sigs[i] : "");
            if (aether_lib_signature_string_type(sig, lib_catalog_field_type, &cs, oty, sizeof(oty)) ||
                aether_lib_signature_slice_result(sig, oty, sizeof(oty)))   /* #4158 */
                needs_own_runtime = 1;
            free(disp);
        }
        for (int r = 0; r < clo_count && !needs_own_runtime; r++) {
            if (strcmp(rec_role[r], "builder") != 0) continue;
            if (!builder_never_uses_config(rec_fn[r])) { needs_own_runtime = 1; break; }
            char* disp = (rec_sig[r] || !rec_fn[r]) ? NULL : fn_signature_string(gen, rec_fn[r]);
            const char* sig = disp ? disp : (rec_sig[r] ? rec_sig[r] : "");
            if (aether_lib_signature_string_type(sig, lib_catalog_field_type, &cs, oty, sizeof(oty)))
                needs_own_runtime = 1;
            free(disp);
        }
    }
    /* #2957: "1.11" adds host_abi, runtime_abi and requires, the duties an
     * importer must perform to use this library, each one it knows by name;
     * one it does not know makes it refuse the library. The 1.10 duty is
     * the outcome check after every call; a returned string is given back;
     * a shared-runtime library makes the program link the shared runtime,
     * whose runtime ABI must be the library's; a library that runs actors
     * has the program run the scheduler. `own_runtime` follows the list
     * where it applies (#3481, below). */
    /* "1.12": a package library's struct records name their module
     * (struct_modules, struct_names). An importer that does not know the
     * `module_structs` duty would declare `ae3d_core__Model` where the
     * program writes `core.Model`, so it refuses the library instead. */
    /* "1.13": a builder's record names the factory it makes its config with
     * (closure_factories). An importer that does not know the
     * `builder_factory` duty would hand the builder a map, so it refuses. */
    /* "1.14": the distinct types a library exports (distinct_names,
     * distinct_bases, distinct_modules), and source signatures that name
     * them or std.quote's Tree (#4101, #4102). An importer that does not
     * know the `distinct_types` duty would meet a type its stub never
     * declares, so a library whose signatures name one requires it. */
    /* "1.15": the modules outside the package whose state the library
     * compiled in (embedded_modules, #4097). Information, not a duty: an
     * older importer, which does not read it, only does not warn. */
    /* "1.16": each exported @quotable function's tree (quote_trees,
     * #4138). A duty: an importer that does not carry it into the stub
     * would build a different tree for a quoted call to the function,
     * silently, so a library with one requires `quote_trees`. */
    /* "1.17": a struct's field spelled by its distinct type, and a call
     * default that names a function of another module of the package. A
     * duty: an older importer declares neither where its stub needs it. */
    int package_names = fields_distinct || s_lib_default_across;
    /* "1.18": the enums (enum_names, enum_members, ..., #4260). A duty when
     * a signature or a struct's field names one: an older importer does not
     * declare it. */
    const char* schema = enums.count > 0 ? "1.18"
                         : package_names ? "1.17"
                         : qtree_count > 0 ? "1.16"
                         : em_count > 0 ? "1.15"
                         : (dt_count > 0 || distinct_named) ? "1.14"
                         : factories_any ? "1.13" : struct_modules ? "1.12" : "1.11";
    char requires[208];
    snprintf(requires, sizeof(requires), "outcome_check%s%s%s%s%s%s%s%s%s",
             strings_returned ? ",string_release" : "",
             gen->lib_shared_runtime ? ",shared_runtime,runtime_abi" : "",
             lib_runs_actors ? ",actors" : "",
             struct_modules ? ",module_structs" : "",
             factories_any ? ",builder_factory" : "",
             distinct_named ? ",distinct_types" : "",
             qtree_count > 0 ? ",quote_trees" : "",
             package_names ? ",package_names" : "",
             enums_needed > 0 ? ",enums" : "");
    /* The plain copy, field by field as the tables (ae_catalog_read). */
    {
        PlainCatalog pc;
        memset(&pc, 0, sizeof(pc));
        PlainCatalog* p = &pc;
        plain_put(p, "AETHER-LIB-CATALOG");
        plain_put(p, "1");
        plain_put(p, schema);
        plain_put(p, AETHER_VERSION);
        plain_put(p, primary_src);
        plain_int(p, fn_count);
        for (int i = 0; i < fn_count; i++) {
            const char* alias = "";
            const char* name = fns[i]->value;
            const char* mod = "";
            lib_fn_identity(fns[i], &alias, &name, &mod);
            ASTNode* cb = fn_c_callback_def(gen, fns[i]);
            const char* cb_sym = cb ? c_callback_symbol(cb) : NULL;
            char* sig = fn_signature_string(gen, fns[i]);
            plain_put(p, name);
            plain_put(p, cb_sym ? cb_sym : alias);
            plain_put(p, sig);
            plain_put(p, fns[i]->source_file ? codegen_output_path(fns[i]->source_file) : "");
            plain_int(p, fns[i]->line);
            free(sig);
        }
        plain_int(p, clo_count);
        for (int r = 0; r < clo_count; r++) {
            int builder = strcmp(rec_role[r], "builder") == 0;
            char* built = NULL;
            if (!rec_sig[r] && builder && rec_fn[r]) built = fn_signature_string(gen, rec_fn[r]);
            plain_put(p, rec_name[r]);
            plain_put(p, rec_role[r]);
            plain_put(p, rec_encl[r]);
            plain_put(p, rec_sig[r] ? rec_sig[r] : built ? built : "");
            free(built);
            int caps = lit_ci[r] >= 0 ? gen->closures[lit_ci[r]].capture_count : 0;
            plain_int(p, caps);
            for (int k = 0; k < caps; k++) {
                const char* cap = gen->closures[lit_ci[r]].captures[k];
                Type* ct = rec_owner[r] ? find_var_type_in_function(rec_owner[r], cap) : NULL;
                plain_put(p, cap ? cap : "");
                plain_put(p, ct ? type_to_string(ct) : "ptr");
            }
            plain_put(p, codegen_output_path(rec_src[r]));
            plain_int(p, rec_line[r]);
        }
        plain_int(p, const_count);
        for (int i = 0; i < const_count; i++) {
            const char* name = const_public_name(consts[i]);
            const char* mod = "";
            int gate = 0;
            lib_const_identity(consts[i], &name, &mod, &gate);
            char* value = lib_const_value_text(program, consts[i]->children[0], consts[i]->node_type);
            plain_put(p, name);
            plain_put(p, const_type[i]);
            plain_put(p, value ? value : "");
            free(value);
        }
        plain_int(p, struct_count);
        for (int i = 0; i < struct_count; i++) {
            ASTNode* sd = structs[i];
            int nf = 0;
            for (int f = 0; f < sd->child_count; f++)
                if (sd->children[f] && sd->children[f]->type == AST_STRUCT_FIELD) nf++;
            plain_put(p, sd->value);
            plain_put(p, sd->annotation ? sd->annotation : "");
            plain_int(p, nf);
            for (int f = 0; f < sd->child_count; f++) {
                ASTNode* fld = sd->children[f];
                if (!fld || fld->type != AST_STRUCT_FIELD) continue;
                const char* ft = cg_type_source_sig(fld->node_type);
                plain_put(p, fld->value);
                plain_put(p, ft ? ft : "");
                plain_put(p, (fld->annotation && strcmp(fld->annotation, "using") == 0) ? "using" : "");
            }
            plain_put(p, sd->source_file ? codegen_output_path(sd->source_file) : "");
            plain_int(p, sd->line);
        }
        plain_int(p, src_sig_needed);
        for (int i = 0; src_sig_needed && i < fn_count; i++)
            plain_put(p, src_sigs[i] ? src_sigs[i] : "");
        /* The module of each function, constant and closure. */
        plain_int(p, pkg_lib);
        for (int i = 0; pkg_lib && i < fn_count; i++) {
            const char* alias = NULL;
            const char* name = NULL;
            const char* mod = "";
            lib_fn_identity(fns[i], &alias, &name, &mod);
            plain_put(p, mod ? mod : "");
        }
        for (int i = 0; pkg_lib && i < const_count; i++) {
            const char* name = NULL;
            const char* mod = "";
            int gate = 0;
            lib_const_identity(consts[i], &name, &mod, &gate);
            plain_put(p, mod ? mod : "");
        }
        for (int r = 0; pkg_lib && r < clo_count; r++) plain_put(p, rec_mod[r] ? rec_mod[r] : "");
        plain_put(p, gen->lib_shared_runtime ? "shared" : NULL);
        plain_int(p, lib_runs_actors ? 1 : 0);
        plain_int(p, config_unused_any);
        for (int r = 0; config_unused_any && r < clo_count; r++)
            plain_int(p, strcmp(rec_role[r], "builder") == 0 && builder_never_uses_config(rec_fn[r]));
        plain_put(p, strings_returned ? lib_string_release_symbol(gen) : NULL);
        plain_put(p, lib_outcome_symbol(gen));
        plain_int(p, AETHER_HOST_ABI);
        plain_macro(p, "AETHER_RUNTIME_ABI_ID");
        plain_put(p, requires);
        plain_int(p, needs_own_runtime);   /* required of an ELF library only (below) */
        plain_int(p, struct_modules);
        for (int i = 0; struct_modules && i < struct_count; i++) {
            const char* owner = module_struct_owner(structs[i]->value);
            plain_put(p, owner ? owner : "");
            plain_put(p, ast_struct_source_name(structs[i]->value));
        }
        plain_int(p, factories_any);
        for (int r = 0; factories_any && r < clo_count; r++) {
            const char* f = strcmp(rec_role[r], "builder") == 0
                            ? lib_builder_factory(gen, rec_fn[r]) : NULL;
            plain_put(p, f ? f : "");
        }
        plain_int(p, dt_count);
        for (int k = 0; k < dt_count; k++) {
            plain_put(p, dt_names[k]);
            plain_put(p, dt_bases[k]);
            plain_put(p, dt_modules[k]);
        }
        plain_int(p, em_count);
        for (int k = 0; k < em_count; k++) plain_put(p, em_mods[k]);
        plain_int(p, qtree_count > 0);
        for (int i = 0; qtree_count > 0 && i < fn_count; i++) plain_put(p, qtrees[i]);
        plain_int(p, enums.count);
        for (int k = 0; k < enums.count; k++) {
            plain_put(p, enums.v[k].cname);
            plain_put(p, enums.v[k].module);
            plain_put(p, enums.v[k].name);
            plain_put(p, enums.v[k].members);
        }
        plain_put(p, "END");
        plain_flush(p);
        fprintf(gen->output, "/* The catalog as text, which `ae` reads from the file without loading it. */\n"
                "struct _AetherLibPlain {%s };\n"
                "static const struct _AetherLibPlain _aether_lib_plain = {\n%s};\n\n",
                pc.members.s, pc.inits.s);
        free(pc.members.s);
        free(pc.inits.s);
        free(pc.lit.s);
    }
    fprintf(gen->output,
        "static const struct _AetherLibMeta _aether_lib_meta = {\n");
    fprintf(gen->output, "    \"%s\", \"", schema);
    fprintf(gen->output, "%s", AETHER_VERSION);   /* the aetherc that wrote it */
    fprintf(gen->output, "\", ");
    emit_lib_metadata_c_string_literal(gen->output, primary_src);
    fprintf(gen->output, ", %d, _aether_lib_fns, ", fn_count);
    if (clo_count > 0) fprintf(gen->output, "%d, _aether_lib_closures, ", clo_count);
    else               fprintf(gen->output, "0, NULL, ");
    if (const_count > 0) fprintf(gen->output, "%d, _aether_lib_consts, ", const_count);
    else                 fprintf(gen->output, "0, NULL, ");
    if (struct_count > 0) fprintf(gen->output, "%d, _aether_lib_structs, ", struct_count);
    else                  fprintf(gen->output, "0, NULL, ");
    if (src_sig_needed && fn_count > 0) fprintf(gen->output, "_aether_lib_src_sigs, ");
    else                                fprintf(gen->output, "NULL, ");
    if (pkg_lib && fn_count > 0) fprintf(gen->output, "_aether_lib_fn_modules, ");
    else                         fprintf(gen->output, "NULL, ");
    if (pkg_lib && const_count > 0) fprintf(gen->output, "_aether_lib_const_modules, ");
    else                            fprintf(gen->output, "NULL, ");
    fprintf(gen->output, "%s, ", gen->lib_shared_runtime ? "\"shared\"" : "NULL");
    if (pkg_lib && clo_count > 0) fprintf(gen->output, "_aether_lib_closure_modules, ");
    else                          fprintf(gen->output, "NULL, ");
    fprintf(gen->output, "%d, %s, ", lib_runs_actors ? 1 : 0,
            config_unused_any ? "_aether_lib_closure_config_unused" : "NULL");
    if (strings_returned) fprintf(gen->output, "\"%s\", ", lib_string_release_symbol(gen));
    else fprintf(gen->output, "NULL, ");
    fprintf(gen->output, "\"%s\",\n", lib_outcome_symbol(gen));
    /* #2957: the host ABI level, the runtime ABI of the headers this C is
     * compiled against (aether_abi.h, the one the stubs check at their
     * first call), and the duties. `own_runtime` only when the C is built
     * for ELF, the one format whose older importers took a library's
     * runtime as the program's (#3481). */
    fprintf(gen->output, "    %d, AETHER_RUNTIME_ABI_ID, \"%s\"\n", AETHER_HOST_ABI, requires);
    if (needs_own_runtime)
        fprintf(gen->output, "#if defined(__ELF__)\n    \",own_runtime\"\n#endif\n");
    fprintf(gen->output, "    , %s, %s\n",
            struct_modules ? "_aether_lib_struct_modules, _aether_lib_struct_names"
                           : "NULL, NULL",
            factories_any ? "_aether_lib_closure_factories" : "NULL");
    if (dt_count > 0)
        fprintf(gen->output, "    , %d, _aether_lib_distinct_names, _aether_lib_distinct_bases,"
                " _aether_lib_distinct_modules\n", dt_count);
    else
        fprintf(gen->output, "    , 0, NULL, NULL, NULL\n");
    if (em_count > 0)
        fprintf(gen->output, "    , %d, _aether_lib_embedded_modules\n", em_count);
    else
        fprintf(gen->output, "    , 0, NULL\n");
    fprintf(gen->output, "    , %s\n", qtree_count > 0 ? "_aether_lib_quote_trees" : "NULL");
    if (enums.count > 0)
        fprintf(gen->output, "    , %d, _aether_lib_enum_names, _aether_lib_enum_modules,"
                " _aether_lib_enum_source_names, _aether_lib_enum_members\n", enums.count);
    else
        fprintf(gen->output, "    , 0, NULL, NULL, NULL, NULL\n");
    fprintf(gen->output, "    , &_aether_lib_plain\n};\n\n");

    /* #996 --emit=csrc: serialize the identical catalog as JSON alongside the
     * C struct. Driven by the same fns[]/closure/const tables emitted above, so
     * the JSON can never drift from aether_lib_meta(). Deterministic and
     * human-diffable (2-space indent, source order) so the source artifact is
     * content-addressable and any language's binding generator can consume it. */
    if (gen->csrc_catalog_file) {
        FILE* j = gen->csrc_catalog_file;
        fputs("{\n", j);
        fputs("  \"schema_version\": ", j); emit_json_string(j, schema);      fputs(",\n", j);
        fputs("  \"aether_version\": ", j); emit_json_string(j, AETHER_VERSION); fputs(",\n", j);
        fputs("  \"primary_source\": ", j); emit_json_string(j, primary_src); fputs(",\n", j);
        fprintf(j, "  \"host_abi\": %d,\n", AETHER_HOST_ABI);
        fputs("  \"runtime_abi\": ", j); emit_json_string(j, AETHER_RUNTIME_ABI_ID); fputs(",\n", j);
        fputs("  \"requires\": [", j);
        for (const char* p = requires; *p;) {
            const char* e = strchr(p, ',');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            if (p != requires) fputs(", ", j);
            emit_json_string(j, cg_intern_n(p, n));
            p += n + (e ? 1 : 0);
        }
        /* Listed as the C names it for an ELF target (above). */
        if (needs_own_runtime) { fputs(", ", j); emit_json_string(j, "own_runtime"); }
        fputs("],\n", j);
        if (gen->lib_shared_runtime) {
            fputs("  \"runtime\": ", j); emit_json_string(j, "shared"); fputs(",\n", j);
        }
        if (lib_runs_actors) fputs("  \"actors\": true,\n", j);
        fputs("  \"outcome\": ", j);
        emit_json_string(j, lib_outcome_symbol(gen));
        fputs(",\n", j);
        if (strings_returned) {
            fputs("  \"string_release\": ", j);
            emit_json_string(j, lib_string_release_symbol(gen));
            fputs(",\n", j);
        }

        /* capabilities: the --with grants this artifact was built with. The
         * emitted C only contains code paths for granted capabilities, so this
         * is the syscall surface a consumer can inspect before compiling it. */
        fputs("  \"capabilities\": [", j);
        const char* caps = gen->csrc_capabilities;
        int cap_first = 1;
        if (caps && caps[0]) {
            const char* start = caps;
            for (const char* p = caps; ; p++) {
                if (*p == ',' || *p == '\0') {
                    if (p > start) {
                        if (!cap_first) fputs(", ", j);
                        cap_first = 0;
                        emit_json_string(j, cg_intern_n(start, (size_t)(p - start)));
                    }
                    if (*p == '\0') break;
                    start = p + 1;
                }
            }
        }
        fputs("],\n", j);

        /* distinct types (schema 1.14, #4101), only when there are any */
        if (dt_count > 0) {
            fputs("  \"distinct_types\": [", j);
            for (int k = 0; k < dt_count; k++) {
                fputs(k ? ",\n    {" : "\n    {", j);
                fputs("\"name\": ", j); emit_json_string(j, dt_names[k]);
                fputs(", \"base\": ", j); emit_json_string(j, dt_bases[k]);
                fputs(", \"module\": ", j); emit_json_string(j, dt_modules[k]);
                fputs("}", j);
            }
            fputs("\n  ],\n", j);
        }

        /* enums (schema 1.18, #4260), only when there are any */
        if (enums.count > 0) {
            fputs("  \"enums\": [", j);
            for (int k = 0; k < enums.count; k++) {
                fputs(k ? ",\n    {" : "\n    {", j);
                fputs("\"name\": ", j); emit_json_string(j, enums.v[k].cname);
                fputs(", \"module\": ", j); emit_json_string(j, enums.v[k].module);
                fputs(", \"aether_name\": ", j); emit_json_string(j, enums.v[k].name);
                fputs(", \"members\": ", j); emit_json_string(j, enums.v[k].members);
                fputs("}", j);
            }
            fputs("\n  ],\n", j);
        }

        /* modules whose state the library compiled in (schema 1.15, #4097) */
        if (em_count > 0) {
            fputs("  \"embedded_modules\": [", j);
            for (int k = 0; k < em_count; k++) {
                if (k) fputs(", ", j);
                emit_json_string(j, em_mods[k]);
            }
            fputs("],\n", j);
        }

        /* functions */
        fputs("  \"functions\": [", j);
        for (int i = 0; i < fn_count; i++) {
            ASTNode* fn = fns[i];
            ASTNode* cb_def = fn_c_callback_def(gen, fn);
            const char* cb_sym = cb_def ? c_callback_symbol(cb_def) : NULL;
            const char* pkg_alias = "";
            const char* pub_name = fn->value;
            const char* pub_module = "";
            lib_fn_identity(fn, &pkg_alias, &pub_name, &pub_module);
            const char* c_sym = cb_sym ? cb_sym : pkg_alias;
            char* sig = fn_signature_string(gen, fn);
            fputs(i == 0 ? "\n" : ",\n", j);
            fputs("    { \"aether_name\": ", j);  emit_json_string(j, pub_name);
            if (module_lib_package()) {
                fputs(", \"module\": ", j); emit_json_string(j, pub_module);
            }
            fputs(", \"c_symbol\": ", j);         emit_json_string(j, c_sym);
            fputs(", \"signature\": ", j);        emit_json_string(j, sig);
            if (src_sig_needed && src_sigs[i]) {
                fputs(", \"source_signature\": ", j); emit_json_string(j, src_sigs[i]);
            }
            if (qtrees[i]) {
                fputs(", \"quote_tree\": ", j); emit_json_string(j, qtrees[i]);
            }
            fputs(", \"source_file\": ", j);      emit_json_string(j, fn->source_file ? codegen_output_path(fn->source_file) : "");
            fprintf(j, ", \"source_line\": %d }", fn->line);
            free(sig);
        }
        fputs(fn_count ? "\n  ],\n" : "],\n", j);

        /* closures (schema 1.1) */
        fputs("  \"closures\": [", j);
        for (int r = 0; r < clo_count; r++) {
            char* built_sig = NULL;
            const char* sig = rec_sig[r];
            if (!sig && strcmp(rec_role[r], "builder") == 0 && rec_fn[r]) {
                built_sig = fn_signature_string(gen, rec_fn[r]); sig = built_sig;
            }
            if (!sig && strcmp(rec_role[r], "builder") == 0) {
                for (int i = 0; i < cfn_count; i++) {
                    if (cfns[i]->value && strcmp(cfns[i]->value, rec_encl[r]) == 0) {
                        built_sig = fn_signature_string(gen, cfns[i]); sig = built_sig; break;
                    }
                }
            }
            fputs(r == 0 ? "\n" : ",\n", j);
            fputs("    { \"name\": ", j);             emit_json_string(j, rec_name[r]);
            fputs(", \"role\": ", j);                 emit_json_string(j, rec_role[r]);
            fputs(", \"enclosing_export\": ", j);     emit_json_string(j, rec_encl[r]);
            if (module_lib_package()) {
                fputs(", \"module\": ", j); emit_json_string(j, rec_mod[r]);
            }
            fputs(", \"signature\": ", j);            emit_json_string(j, sig ? sig : "");
            if (strcmp(rec_role[r], "builder") == 0 && builder_never_uses_config(rec_fn[r]))
                fputs(", \"config_unused\": true", j);
            if (strcmp(rec_role[r], "builder") == 0 && lib_builder_factory(gen, rec_fn[r])) {
                fputs(", \"factory\": ", j);
                emit_json_string(j, lib_builder_factory(gen, rec_fn[r]));
            }
            fputs(", \"captures\": [", j);
            if (lit_ci[r] >= 0 && gen->closures[lit_ci[r]].capture_count > 0) {
                ASTNode* owner = NULL;
                for (int i = 0; i < cfn_count; i++) {
                    if (cfns[i]->value && strcmp(cfns[i]->value, rec_encl[r]) == 0) { owner = cfns[i]; break; }
                }
                int cap_n = gen->closures[lit_ci[r]].capture_count;
                for (int k = 0; k < cap_n; k++) {
                    const char* cap_name = gen->closures[lit_ci[r]].captures[k];
                    Type* ct = owner ? find_var_type_in_function(owner, cap_name) : NULL;
                    if (k) fputs(", ", j);
                    fputs("{ \"name\": ", j);  emit_json_string(j, cap_name ? cap_name : "");
                    fputs(", \"type\": ", j);  emit_json_string(j, ct ? type_to_string(ct) : "ptr");
                    fputs(" }", j);
                }
            }
            fputs("]", j);
            fputs(", \"source_file\": ", j);  emit_json_string(j, rec_src[r] ? codegen_output_path(rec_src[r]) : "");
            fprintf(j, ", \"source_line\": %d }", rec_line[r]);
            free(built_sig);
        }
        fputs(clo_count ? "\n  ],\n" : "],\n", j);

        /* constants (schema 1.2) */
        fputs("  \"constants\": [", j);
        for (int i = 0; i < const_count; i++) {
            ASTNode* cd = consts[i];
            ASTNode* lit = cd->child_count > 0 ? cd->children[0] : NULL;
            const char* val = (lit && lit->type == AST_LITERAL && lit->value) ? lit->value : "";
            const char* c_name = const_public_name(cd);
            const char* c_module = "";
            int entry_gate = 0;
            lib_const_identity(cd, &c_name, &c_module, &entry_gate);
            fputs(i == 0 ? "\n" : ",\n", j);
            fputs("    { \"name\": ", j);   emit_json_string(j, c_name);
            fputs(", \"type\": ", j);       emit_json_string(j, const_type[i]);
            fputs(", \"value\": ", j);      emit_json_string(j, val);
            if (module_lib_package()) {
                fputs(", \"module\": ", j); emit_json_string(j, c_module);
            }
            fputs(" }", j);
        }
        fputs(const_count ? "\n  ]" : "]", j);
        /* structs (schema 1.3) */
        if (struct_count > 0) {
            fputs(",\n  \"structs\": [", j);
            for (int i = 0; i < struct_count; i++) {
                ASTNode* sd = structs[i];
                fputs(i == 0 ? "\n" : ",\n", j);
                fputs("    { \"name\": ", j);  emit_json_string(j, sd->value);
                fputs(", \"kind\": ", j);      emit_json_string(j, sd->annotation ? sd->annotation : "");
                fputs(", \"fields\": [", j);
                int nf = 0;
                for (int f = 0; f < sd->child_count; f++) {
                    ASTNode* fld = sd->children[f];
                    if (!fld || fld->type != AST_STRUCT_FIELD) continue;
                    const char* tbuf = cg_type_source_sig(fld->node_type);
                    if (!tbuf) tbuf = "";
                    if (nf++) fputs(", ", j);
                    fputs("{ \"name\": ", j);  emit_json_string(j, fld->value);
                    fputs(", \"type\": ", j);  emit_json_string(j, tbuf);
                    fputs(", \"flags\": ", j);
                    emit_json_string(j, (fld->annotation && strcmp(fld->annotation, "using") == 0) ? "using" : "");
                    fputs(" }", j);
                }
                fputs("]", j);
                /* Schema 1.12: the module a package library's struct is
                 * declared in, and its source name. */
                if (struct_modules) {
                    const char* owner = module_struct_owner(sd->value);
                    fputs(", \"module\": ", j);  emit_json_string(j, owner ? owner : "");
                    fputs(", \"aether_name\": ", j);
                    emit_json_string(j, ast_struct_source_name(sd->value));
                }
                fputs(", \"source_file\": ", j);  emit_json_string(j, sd->source_file ? codegen_output_path(sd->source_file) : "");
                fprintf(j, ", \"source_line\": %d }", sd->line);
            }
            fputs("\n  ]", j);
        }
        fputs("\n}\n", j);
    }

    for (int r = 0; r < clo_count; r++) free(rec_sig[r]);
    for (int i = 0; i < fn_count; i++) free(src_sigs[i]);
    free(src_sigs);
    s_lib_distinct_names = NULL;
    s_lib_distinct_count = 0;
    free(enums.v);
    free(dt_names);
    free(dt_bases);
    free(dt_modules);
    free(em_mods);
    for (int i = 0; i < fn_count; i++) free(qtrees[i]);
    free(qtrees);
    free(structs);
    free(cfns);
    free(lit_ci); free(cap_arr_id); free(rec_name); free(rec_role);
    free(rec_encl); free(rec_sig); free(rec_src); free(rec_line);
    free(rec_fn); free(rec_mod); free(rec_owner);
    free(consts); free(const_type);
    if (export_names) free(export_names);

    /* The exported entry point. Returns a pointer to the static
     * meta struct. The local `_AetherLibMeta` tag is layout-
     * compatible with the host's `AetherLibMeta` declared in
     * runtime/aether_lib_meta.h — direct callers including the
     * header see the canonical name; dlsym callers cast the
     * function-pointer to whatever return type they want. Either
     * works because the C linker resolves on symbol name alone,
     * not signature.
     *
     * Weak linkage (#1590): an orchestrator-driven multi-TU build
     * (aeb's shape — one --emit=lib C per module, one final link)
     * otherwise gets one external aether_lib_meta per TU and dies
     * with duplicate-symbol errors, forcing back exactly the
     * -Wl,--allow-multiple-definition escape hatch the 0.539
     * static-clone link model retired (and which ld64 rejects).
     * Weak keeps the lone-.so dlsym contract byte-identical (a
     * single definition still wins) while an N-TU link resolves to
     * the first TU's catalog and proceeds. GCC/Clang/MinGW all
     * honour the attribute across ELF/Mach-O/COFF; the non-GNU
     * fallback keeps the old strong emission (single-TU only). */
    fprintf(gen->output,
        "/* Weak: N --emit=lib TUs may be linked into one artifact (#1590).\n"
        " * PE cannot export a weak definition, so a single-TU Windows DLL is\n"
        " * compiled with -DAETHER_LIB_META_WEAK= (empty: strong), as ae does. */\n"
        "#ifndef AETHER_LIB_META_WEAK\n"
        "#  if defined(__GNUC__) || defined(__clang__)\n"
        "#    define AETHER_LIB_META_WEAK __attribute__((weak))\n"
        "#  else\n"
        "#    define AETHER_LIB_META_WEAK\n"
        "#  endif\n"
        "#endif\n"
        "AETHER_LIB_META_WEAK const struct _AetherLibMeta* aether_lib_meta(void) {\n"
        "    return &_aether_lib_meta;\n"
        "}\n\n");

    free(fns);
}

// --emit-main=<func> shim. Issue #268.3.
//
/* #1333: emit the message-id to name table used by message tracing.
 *
 * The runtime records msg.type, an integer the message registry assigned. Only
 * the compiler knows the names behind those ids, so it writes them out as a
 * static table and registers it at startup. Indexed by id with NULL for the
 * gaps (the reserved IO_READY id is not dense with the user ones), so a lookup
 * is a bounds check and a load.
 *
 * Everything here sits inside `#ifdef AETHER_TRACE`: without the flag the
 * generated C contains no table, no call, and no reference to the tracing
 * runtime at all. */
static void emit_trace_message_name_table(CodeGenerator* gen) {
    if (!gen || !gen->message_registry) return;

    int max_id = -1;
    for (MessageDef* m = gen->message_registry->messages; m; m = m->next) {
        if (m->message_id > max_id) max_id = m->message_id;
    }
    if (max_id < 0) return;

    /* A pathological reserved id would make the table enormous for no gain;
     * the trace falls back to printing the raw id in that case. */
    if (max_id > 4096) return;

    print_line(gen, "#ifdef AETHER_TRACE");
    /* Declared here rather than via an include: the generated C is compiled
     * with a variety of include sets and this keeps the table self-contained. */
    print_line(gen, "extern void aether_trace_register_message_names(const char* const*, int, int);");
    fprintf(gen->output, "static const char* const _aether_trace_msg_names[%d] = {\n", max_id + 1);
    for (int id = 0; id <= max_id; id++) {
        const char* name = NULL;
        for (MessageDef* m = gen->message_registry->messages; m; m = m->next) {
            if (m->message_id == id) { name = m->name; break; }
        }
        if (name) fprintf(gen->output, "    [%d] = \"%s\",\n", id, name);
    }
    fprintf(gen->output, "};\n");
    print_line(gen, "aether_trace_register_message_names(_aether_trace_msg_names, %d, 0);", max_id + 1);
    print_line(gen, "#endif");
    print_line(gen, "");
}

// Emits a thin `int main(int argc, char** argv)` that calls the named
// Aether function. Lets one source compile to both a loadable library
// (`aether_*` exports) AND a regular binary (with this main as entry),
// closing the symmetry between --emit=exe and --emit=lib.
//
// Validation:
//   - The target must be a top-level Aether function defined in this TU
//     (not an extern, not an actor/struct/message). Compile error if
//     missing or wrong shape.
//   - Zero parameters required (the shim is a 'no-arg entry'; passing
//     argv into the Aether function is a separate, larger feature).
//   - Return type may be int / int32 / int64 (passed through as exit
//     code) or void (always returns 0). Other return types are an
//     error — the C `main` signature is fixed.
static void emit_main_shim_for_target(CodeGenerator* gen, ASTNode* program) {
    if (!gen || !gen->emit_main_target || !program) return;
    if (!gen->emit_lib) {
        // --emit-main is only meaningful with --emit=lib; if the user
        // is on --emit=exe, the program already has its own main()
        // (or would, via AST_MAIN_FUNCTION). Quietly ignore rather
        // than fail — the flag combination is the user's choice.
        return;
    }

    const char* target = gen->emit_main_target;
    ASTNode* fn = NULL;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        ASTNode* candidate = c;
        if (c && c->type == AST_EXPORT_STATEMENT && c->child_count > 0) {
            candidate = c->children[0];
        }
        if (!candidate || !candidate->value) continue;
        if (candidate->type != AST_FUNCTION_DEFINITION) continue;
        if (strcmp(candidate->value, target) != 0) continue;
        fn = candidate;
        break;
    }
    if (!fn) {
        const char* msg = "";
        msg = aether_internf(
                 "--emit-main=%s: no top-level function named '%s' in this translation unit",
                 target, target);
        AetherError e = {NULL, NULL, 0, 0, msg,
                         "name a function defined at the top level of this file (or one of its directly-merged modules)",
                         NULL, AETHER_ERR_NONE};
        aether_error_report(&e);
        return;
    }

    // Reject non-zero-arg targets — the shim signature is fixed.
    int param_count = 0;
    for (int p = 0; p < fn->child_count; p++) {
        ASTNode* c = fn->children[p];
        if (c->type == AST_GUARD_CLAUSE || c->type == AST_BLOCK) continue;
        if (c->type == AST_VARIABLE_DECLARATION || c->type == AST_PATTERN_VARIABLE ||
            c->type == AST_PATTERN_LITERAL    || c->type == AST_PATTERN_LIST     ||
            c->type == AST_PATTERN_CONS       || c->type == AST_PATTERN_STRUCT) {
            param_count++;
        }
    }
    if (param_count != 0) {
        const char* msg = "";
        msg = aether_internf(
                 "--emit-main=%s: target function takes %d parameter(s); the shim entry must be zero-arg",
                 target, param_count);
        AetherError e = {NULL, NULL, fn->line, fn->column, msg,
                         "rewrite the target as a zero-arg wrapper, or call it from a zero-arg helper that the shim points at",
                         NULL, AETHER_ERR_NONE};
        aether_error_report(&e);
        return;
    }

    // Decide whether to forward the target's return value as the exit code.
    int returns_int = 0;
    int returns_void = 0;
    if (fn->node_type) {
        switch (fn->node_type->kind) {
            case TYPE_INT: case TYPE_INT64:
                returns_int = 1; break;
            case TYPE_VOID: case TYPE_UNKNOWN:
                returns_void = 1; break;
            default:
                break;
        }
    } else {
        returns_void = 1;
    }
    if (!returns_int && !returns_void && !has_return_value(fn)) {
        returns_void = 1;
    }
    if (!returns_int && !returns_void) {
        const char* msg = "";
        msg = aether_internf(
                 "--emit-main=%s: target function's return type isn't int / int32 / int64 / void; can't be forwarded as a process exit code",
                 target);
        AetherError e = {NULL, NULL, fn->line, fn->column, msg,
                         "make the target return int (the exit code) or void",
                         NULL, AETHER_ERR_NONE};
        aether_error_report(&e);
        return;
    }

    fprintf(gen->output, "\n/* --- main(argc,argv) shim (--emit-main=%s) --- */\n", target);
    fprintf(gen->output, "int main(int argc, char** argv) {\n");
    fprintf(gen->output, "    (void)argc; (void)argv;\n");
    if (returns_int) {
        fprintf(gen->output, "    return (int)%s();\n", target);
    } else {
        fprintf(gen->output, "    %s();\n", target);
        fprintf(gen->output, "    return 0;\n");
    }
    fprintf(gen->output, "}\n");
}

// Emit a typedef for a tuple type if not already emitted
static void emit_struct_in_order(CodeGenerator* gen, ASTNode* program, int i, char* state);
static void emit_sum_in_order(CodeGenerator* gen, ASTNode* program, int i, char* state);

/* `t name` as a C member declaration: an array's length follows the name
 * (`const char* _0[2]`); `const char*[2] _0` is not C. */
const char* c_member_decl(Type* t, const char* name) {
    if (t && t->kind == TYPE_ARRAY && t->array_size > 0)
        return c_member_decl(t->element_type, cg_internf("%s[%d]", name, t->array_size));
    return cg_internf("%s %s", get_c_type(t), name);
}

/* The struct definitions and the optional and tuple typedefs a value of
 * type `t` needs complete, emitted first (emit_struct_in_order). */
static void emit_value_type_deps(CodeGenerator* gen, ASTNode* program, Type* t, char* state) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_ARRAY:
        if (type_is_sized_array(t)) emit_value_type_deps(gen, program, t->element_type, state);
        return;
    case TYPE_OPTIONAL:
        emit_value_type_deps(gen, program, t->element_type, state);
        ensure_optional_typedef(gen, t);
        return;
    case TYPE_TUPLE:
        for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
            emit_value_type_deps(gen, program, t->tuple_types[i], state);
        ensure_tuple_typedef(gen, t);
        return;
    case TYPE_STRUCT:
        for (int i = 0; t->struct_name && i < program->child_count; i++) {
            ASTNode* sd = program->children[i];
            if (sd && sd->type == AST_STRUCT_DEFINITION && sd->value &&
                strcmp(sd->value, t->struct_name) == 0) {
                emit_struct_in_order(gen, program, i, state);
                return;
            }
        }
        return;
    case TYPE_FUNCTION:
        /* #3000: a typed function pointer's declarator names the types of
         * its parameters and result, so an optional's or a tuple's typedef
         * goes first: `int (*f)(ae_opt_int)` in a struct came before
         * `ae_opt_int` and was not C. A struct there need not be complete. */
        if (!t->is_fnptr) return;
        for (int i = 0; t->param_types && i < t->param_count; i++) {
            Type* pt = t->param_types[i];
            if (pt && (pt->kind == TYPE_OPTIONAL || pt->kind == TYPE_TUPLE))
                emit_value_type_deps(gen, program, pt, state);
        }
        if (t->return_type && (t->return_type->kind == TYPE_OPTIONAL ||
                               t->return_type->kind == TYPE_TUPLE))
            emit_value_type_deps(gen, program, t->return_type, state);
        return;
    case TYPE_SUM:
        /* #2985: a sum held by value embeds its variants: its typedef and
         * theirs go first. */
        for (int i = 0; t->struct_name && i < program->child_count; i++) {
            ASTNode* sd = program->children[i];
            if (sd && sd->type == AST_SUM_TYPE_DEF && sd->value &&
                strcmp(sd->value, t->struct_name) == 0) {
                emit_sum_in_order(gen, program, i, state);
                return;
            }
        }
        return;
    default:
        return;
    }
}

static void emit_message_definition(CodeGenerator* gen, ASTNode* child);

/* #4018: message `name`'s definition, at the top level of the program. */
static ASTNode* message_definition_named(ASTNode* program, const char* name) {
    for (int i = 0; program && name && i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (c && c->type == AST_EXPORT_STATEMENT && c->child_count > 0) c = c->children[0];
        if (c && c->type == AST_MESSAGE_DEFINITION && c->value && strcmp(c->value, name) == 0)
            return c;
    }
    return NULL;
}

/* #4018: the messages the program holds as values. A message's value
 * struct ops are emitted only for these, so a program that only sends
 * literals compiles to the C it did before. A value is any place typed by
 * the message: a local (a hidden binding too), a parameter, a return, a
 * field or an element, which the typed tree records in a node_type. */
static const char** g_msg_value_names;
static char* g_msg_value_used;
static int g_msg_value_count;

static void mark_message_value_type(Type* t) {
    if (!t) return;
    if (t->kind == TYPE_STRUCT && t->struct_name) {
        for (int i = 0; i < g_msg_value_count; i++)
            if (strcmp(g_msg_value_names[i], t->struct_name) == 0) g_msg_value_used[i] = 1;
    }
    mark_message_value_type(t->element_type);
    mark_message_value_type(t->return_type);
    for (int i = 0; t->tuple_types && i < t->tuple_count; i++)
        mark_message_value_type(t->tuple_types[i]);
    for (int i = 0; t->param_types && i < t->param_count; i++)
        mark_message_value_type(t->param_types[i]);
}

static void mark_message_values(ASTNode* n) {
    if (!n) return;
    /* A value struct's own fields name the message's field types, not a
     * use of any message as a value. */
    if (ast_is_message_value_struct(n)) return;
    /* `sizeof(Add)` measures the message's typedef; it holds no value. */
    if (n->type == AST_SIZEOF || n->type == AST_OFFSETOF) return;
    mark_message_value_type(n->node_type);
    for (int i = 0; i < n->child_count; i++) mark_message_values(n->children[i]);
}

static void collect_message_values(ASTNode* program) {
    free(g_msg_value_names);
    free(g_msg_value_used);
    g_msg_value_names = NULL;
    g_msg_value_used = NULL;
    g_msg_value_count = 0;
    int n = 0;
    for (int i = 0; program && i < program->child_count; i++)
        if (ast_is_message_value_struct(program->children[i])) n++;
    if (n == 0) return;
    g_msg_value_names = (const char**)calloc((size_t)n, sizeof(char*));
    g_msg_value_used = (char*)calloc((size_t)n, 1);
    if (!g_msg_value_names || !g_msg_value_used) {
        fprintf(stderr, "aetherc: out of memory collecting message values\n");
        exit(1);
    }
    for (int i = 0; i < program->child_count; i++)
        if (ast_is_message_value_struct(program->children[i]))
            g_msg_value_names[g_msg_value_count++] = program->children[i]->value;
    mark_message_values(program);
}

static int message_value_used(const char* name) {
    for (int i = 0; name && i < g_msg_value_count; i++)
        if (strcmp(g_msg_value_names[i], name) == 0) return g_msg_value_used[i];
    return 0;
}

static void emit_struct_in_order(CodeGenerator* gen, ASTNode* program, int i, char* state) {
    if (state[i]) return;
    state[i] = 1;
    ASTNode* sd = program->children[i];
    /* #4018: a struct holds a message value by value, so the message is
     * complete before it: emitted here, ahead of the rest, which skip it,
     * after what its fields embed and the prototypes its release calls, as
     * for a struct (emit_struct_ops). */
    if (ast_is_message_value_struct(sd)) {
        ASTNode* m = message_definition_named(program, sd->value);
        if (!m || lookup_message(gen->message_registry, m->value)) return;
        for (int f = 0; f < m->child_count; f++) {
            ASTNode* fld = m->children[f];
            if (fld && fld->type == AST_MESSAGE_FIELD)
                emit_value_type_deps(gen, program, fld->node_type, state);
        }
        for (int f = 0; f < m->child_count; f++) {
            ASTNode* fld = m->children[f];
            if (fld && fld->type == AST_MESSAGE_FIELD) own_emit_prototypes(gen, fld->node_type);
        }
        emit_message_definition(gen, m);
        return;
    }
    for (int f = 0; f < sd->child_count; f++) {
        ASTNode* fld = sd->children[f];
        if (fld && fld->type == AST_STRUCT_FIELD)
            emit_value_type_deps(gen, program, fld->node_type, state);
    }
    generate_struct_definition(gen, sd);
}

/* #2985: a sum's typedef, after the variant structs its union embeds by
 * value, once: where a struct field first needs it, or with the rest. */
static void emit_sum_in_order(CodeGenerator* gen, ASTNode* program, int i, char* state) {
    if (state[i]) return;
    state[i] = 1;
    ASTNode* def = program->children[i];
    for (int v = 0; v < def->child_count; v++) {
        ASTNode* var = def->children[v];
        if (!var || var->type != AST_IDENTIFIER || !var->value) continue;
        for (int j = 0; j < program->child_count; j++) {
            ASTNode* sd = program->children[j];
            if (sd && sd->type == AST_STRUCT_DEFINITION && sd->value &&
                strcmp(sd->value, var->value) == 0) {
                emit_struct_in_order(gen, program, j, state);
                break;
            }
        }
    }
    emit_sum_typedef(gen, def);
}

void ensure_tuple_typedef(CodeGenerator* gen, Type* type) {
    if (!type || type->kind != TYPE_TUPLE) return;
    const char* name = get_c_type(type);

    // Check if already emitted
    for (int i = 0; i < gen->tuple_type_count; i++) {
        if (strcmp(gen->tuple_type_names[i], name) == 0) return;
    }

    /* #2652: an element the tuple embeds by value whose type is a typedef
     * of its own (`ae_opt_string` for a `string?`, `_tuple_...` for a
     * nested tuple) is declared first. The optional typedefs were emitted
     * after every tuple's, so `-> (string?, int)` named an unknown type. */
    for (int i = 0; i < type->tuple_count; i++) {
        Type* et = type->tuple_types ? type->tuple_types[i] : NULL;
        if (et && et->kind == TYPE_OPTIONAL) ensure_optional_typedef(gen, et);
        else if (et && et->kind == TYPE_TUPLE) ensure_tuple_typedef(gen, et);
    }

    // Emit typedef
    fprintf(gen->output, "typedef struct { ");
    for (int i = 0; i < type->tuple_count; i++) {
        fprintf(gen->output, "%s; ", c_member_decl(type->tuple_types[i], cg_internf("_%d", i)));
    }
    fprintf(gen->output, "} %s;\n", name);

    // Register
    if (gen->tuple_type_count >= gen->tuple_type_capacity) {
        gen->tuple_type_capacity = gen->tuple_type_capacity ? gen->tuple_type_capacity * 2 : 8;
        gen->tuple_type_names = aether_xrealloc(gen->tuple_type_names, gen->tuple_type_capacity * sizeof(char*));
    }
    gen->tuple_type_names[gen->tuple_type_count++] = strdup(name);
}

/* #2894: C has no array results, so a function returning a fixed-size
 * array returns it in a struct of its own, `typedef struct { E a[N]; } W;`.
 * The C type a result of type `t` is spelled with: that struct for an
 * array, the type's own spelling for anything else. */
const char* c_result_type(Type* t) {
    if (!t || t->kind != TYPE_ARRAY || t->array_size <= 0) return get_c_type(t);
    const char* e = get_c_type(t->element_type);
    size_t n = strlen(e);
    char* id = (char*)aether_xrealloc(NULL, n + 1);
    for (size_t i = 0; i < n; i++) {
        char c = e[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '_';
        id[i] = ok ? c : '_';
    }
    const char* name = cg_internf("_ae_res_%d_%.*s", t->array_size, (int)n, id);
    free(id);
    return name;
}

static void ensure_result_typedef(CodeGenerator* gen, Type* t) {
    if (!t || t->kind != TYPE_ARRAY || t->array_size <= 0) return;
    const char* name = c_result_type(t);
    for (int i = 0; i < gen->tuple_type_count; i++)
        if (strcmp(gen->tuple_type_names[i], name) == 0) return;
    Type* e = t->element_type;
    if (e && e->kind == TYPE_TUPLE) ensure_tuple_typedef(gen, e);
    else if (e && e->kind == TYPE_OPTIONAL) ensure_optional_typedef(gen, e);
    fprintf(gen->output, "typedef struct { %s; } %s;\n", c_member_decl(t, "a"), name);
    if (gen->tuple_type_count >= gen->tuple_type_capacity) {
        gen->tuple_type_capacity = gen->tuple_type_capacity ? gen->tuple_type_capacity * 2 : 8;
        gen->tuple_type_names = aether_xrealloc(gen->tuple_type_names,
                                                gen->tuple_type_capacity * sizeof(char*));
    }
    gen->tuple_type_names[gen->tuple_type_count++] = strdup(name);
}

/* Every array a function returns (closures and function types return
 * none: the type checker refuses them), an extern declared `-> T[N]
 * @aether` (#4258), and every one an ask, a reply, an `or` or a `!` hands
 * over. */
void collect_result_typedefs(CodeGenerator* gen, ASTNode* node) {
    if (!node) return;
    if ((node->type == AST_FUNCTION_DEFINITION || node->type == AST_BUILDER_FUNCTION ||
         node->type == AST_EXTERN_FUNCTION) && node->node_type)
        ensure_result_typedef(gen, node->node_type);
    /* So does every other expression that hands one over in its struct
     * (array_value_in_struct), and a reply of one. */
    if (node->type == AST_SEND_ASK || node->type == AST_OR_ELSE || node->type == AST_TUPLE_UNWRAP)
        ensure_result_typedef(gen, node->node_type);
    if (node->type == AST_SEND_ASK && node->node_type && node->node_type->kind == TYPE_TUPLE &&
        node->node_type->tuple_count > 0)   /* `v, err = a ? Msg {}` */
        ensure_result_typedef(gen, node->node_type->tuple_types[0]);
    if (node->type == AST_REPLY_STATEMENT && node->child_count > 0 && node->children[0])
        ensure_result_typedef(gen, node->children[0]->node_type);
    if (node->type == AST_IMPORT_STATEMENT && node->value) {
        AetherModule* m = module_find(node->value);
        for (int i = 0; m && m->ast && i < m->ast->child_count; i++)
            if (m->ast->children[i] && m->ast->children[i]->type == AST_EXTERN_FUNCTION)
                ensure_result_typedef(gen, m->ast->children[i]->node_type);
    }
    for (int i = 0; i < node->child_count; i++) collect_result_typedefs(gen, node->children[i]);
}

// #340: emit `typedef struct { bool has; <T> val; } ae_opt_<T>;` once per
// concrete optional type. Skips optional-of-unknown (an unpinned `none` that
// never reached a concrete context — it produces no storage).
void ensure_optional_typedef(CodeGenerator* gen, Type* type) {
    if (!type || type->kind != TYPE_OPTIONAL) return;
    if (!type->element_type || type->element_type->kind == TYPE_UNKNOWN) return;
    const char* name = get_c_type(type);
    for (int i = 0; i < gen->opt_type_count; i++) {
        if (strcmp(gen->opt_type_names[i], name) == 0) return;
    }
    /* #2652: an optional tuple embeds the tuple's typedef, declared first. */
    if (type->element_type->kind == TYPE_TUPLE) ensure_tuple_typedef(gen, type->element_type);
    const char* opt_name = name;
    fprintf(gen->output, "typedef struct { int has; %s; } %s;\n",
            c_member_decl(type->element_type, "val"), opt_name);
    if (gen->opt_type_count >= gen->opt_type_capacity) {
        gen->opt_type_capacity = gen->opt_type_capacity ? gen->opt_type_capacity * 2 : 8;
        gen->opt_type_names = aether_xrealloc(gen->opt_type_names, gen->opt_type_capacity * sizeof(char*));
    }
    gen->opt_type_names[gen->opt_type_count++] = strdup(opt_name);
}

/* Is every part of the tuple `t` a type C can spell (nothing left unknown)? */
static int tuple_parts_known(const Type* t) {
    for (int i = 0; t && i < t->tuple_count; i++) {
        const Type* p = t->tuple_types ? t->tuple_types[i] : NULL;
        if (!p || p->kind == TYPE_UNKNOWN || p->kind == TYPE_VOID) return 0;
        if (p->kind == TYPE_TUPLE && !tuple_parts_known(p)) return 0;
    }
    return t != NULL;
}

/* #3077: the typedef of every tuple type a node of the program has, ahead
 * of the functions, as collect_optional_typedefs does for optionals. A
 * tuple local whose type no signature names and that owns nothing (`t =
 * (null, 1)`, `(p, 1)` with p a `ptr`) had its typedef emitted where its
 * destructure was generated, after the declaration that names it ("unknown
 * type name '_tuple_ptr_int'"); one that owns a string got its own from
 * the composite pass (emit_own_ops). */
void collect_tuple_typedefs(CodeGenerator* gen, ASTNode* node) {
    if (!node) return;
    if (node->node_type && node->node_type->kind == TYPE_TUPLE &&
        tuple_parts_known(node->node_type))
        ensure_tuple_typedef(gen, node->node_type);
    for (int i = 0; i < node->child_count; i++) collect_tuple_typedefs(gen, node->children[i]);
}

// #340: walk the whole program AST, emitting an optional typedef for every
// concrete `T?` that appears as a node's type (var/param/field/return/expr).
// Optional typedefs must precede the function bodies that use them, so this
// runs in the type-emission pre-pass.
//
// The `T?` may be the element of a slice, an array or a pointer the type is
// of: `int?[]` is an AetherSlice, whose elements the function bodies read and
// write as `ae_opt_int`, and no node of the program need be an `int?` itself.
static void ensure_optional_typedefs_in(CodeGenerator* gen, Type* t) {
    while (t && (t->kind == TYPE_ARRAY || t->kind == TYPE_PTR)) t = t->element_type;
    if (t && t->kind == TYPE_OPTIONAL) {
        ensure_optional_typedefs_in(gen, t->element_type);
        ensure_optional_typedef(gen, t);
    }
}

void collect_optional_typedefs(CodeGenerator* gen, ASTNode* node) {
    if (!node) return;
    ensure_optional_typedefs_in(gen, node->node_type);
    for (int i = 0; i < node->child_count; i++) {
        collect_optional_typedefs(gen, node->children[i]);
    }
}

// #914: emit a sum/variant type's C lowering — a tag enum plus a tagged union
// embedding each variant struct by value:
//   typedef enum { Shape__Circle, Shape__Rect } Shape_tag;
//   typedef struct Shape { Shape_tag tag; union { Circle Circle_; Rect Rect_; } data; } Shape;
// Emitted after all struct bodies (the union members embed the variants by
// value) and before function forward declarations.
void emit_sum_typedef(CodeGenerator* gen, ASTNode* def) {
    if (!def || def->type != AST_SUM_TYPE_DEF || !def->value) return;
    const char* name = def->value;
    fprintf(gen->output, "typedef enum { ");
    int n = 0;
    for (int i = 0; i < def->child_count; i++) {
        ASTNode* v = def->children[i];
        if (!v || v->type != AST_IDENTIFIER || !v->value) continue;
        if (n > 0) fprintf(gen->output, ", ");
        fprintf(gen->output, "%s__%s", name, v->value);
        n++;
    }
    fprintf(gen->output, " } %s_tag;\n", name);
    fprintf(gen->output, "typedef struct %s {\n    %s_tag tag;\n    union {\n", name, name);
    for (int i = 0; i < def->child_count; i++) {
        ASTNode* v = def->children[i];
        if (!v || v->type != AST_IDENTIFIER || !v->value) continue;
        fprintf(gen->output, "        %s %s_;\n", v->value, v->value);
    }
    fprintf(gen->output, "    } data;\n} %s;\n", name);
}

// #1044: emit an enum's C lowering, `typedef enum { Name_Member [= v], ... }
// Name;`. A member with an explicit value emits `= <value>`; the rest rely on
// C's auto-increment (previous + 1, first defaults to 0), which matches the
// Aether semantics exactly. Zero runtime cost; the members are the C constants
// that `Enum.Member` resolves to.
void emit_enum_typedef(CodeGenerator* gen, ASTNode* def) {
    if (!def || def->type != AST_ENUM_DEFINITION || !def->value) return;
    const char* name = def->value;
    fprintf(gen->output, "typedef enum {");
    int n = 0;
    for (int i = 0; i < def->child_count; i++) {
        ASTNode* m = def->children[i];
        if (!m || m->type != AST_ENUM_MEMBER || !m->value) continue;
        fprintf(gen->output, "%s %s_%s", n > 0 ? "," : "", name, m->value);
        if (m->child_count > 0 && m->children[0]) {
            /* The value itself when it is known here: the constants an
             * expression names are declared after this. */
            int64_t v;
            fprintf(gen->output, " = ");
            if (contract_eval_int64(m->children[0], gen->program, &v))
                fprintf(gen->output, "%lld", (long long)v);
            else
                generate_expression(gen, m->children[0]);
        }
        n++;
    }
    fprintf(gen->output, " } %s;\n", name);
}

const char* get_c_operator(const char* aether_op) {
    if (!aether_op) return "";
    
    if (strcmp(aether_op, "&&") == 0) return "&&";
    if (strcmp(aether_op, "||") == 0) return "||";
    if (strcmp(aether_op, "==") == 0) return "==";
    if (strcmp(aether_op, "!=") == 0) return "!=";
    if (strcmp(aether_op, "<") == 0) return "<";
    if (strcmp(aether_op, "<=") == 0) return "<=";
    if (strcmp(aether_op, ">") == 0) return ">";
    if (strcmp(aether_op, ">=") == 0) return ">=";
    if (strcmp(aether_op, "+") == 0) return "+";
    if (strcmp(aether_op, "-") == 0) return "-";
    if (strcmp(aether_op, "*") == 0) return "*";
    if (strcmp(aether_op, "/") == 0) return "/";
    if (strcmp(aether_op, "%") == 0) return "%";
    if (strcmp(aether_op, "!") == 0) return "!";
    if (strcmp(aether_op, "=") == 0) return "=";
    if (strcmp(aether_op, "++") == 0) return "++";
    if (strcmp(aether_op, "--") == 0) return "--";
    if (strcmp(aether_op, "&") == 0) return "&";
    if (strcmp(aether_op, "|") == 0) return "|";
    if (strcmp(aether_op, "^") == 0) return "^";
    if (strcmp(aether_op, "~") == 0) return "~";
    if (strcmp(aether_op, "<<") == 0) return "<<";
    if (strcmp(aether_op, ">>") == 0) return ">>";

    return aether_op;
}

void generate_type(CodeGenerator* gen, Type* type) {
    fprintf(gen->output, "%s", get_c_type(type));
}

/* #750: emit a C function-pointer declarator for a `fn(...)->R`
 * (TYPE_FUNCTION, is_fnptr) parameter. The pointed-to name must sit
 * INSIDE the `(*...)`, so this can't use the plain `<type> <name>`
 * shape get_c_type provides (is_fnptr collapses to "void*" there).
 *   name != NULL  ->  `R (*name)(T1, T2)`   (a definition parameter)
 *   name == NULL  ->  `R (*)(T1, T2)`       (a prototype's abstract declarator)
 * The element type strings mirror the call-site cast in codegen_expr.c
 * so a fn-ptr param, its prototype, and a call through it all agree. */
void emit_fnptr_decl(CodeGenerator* gen, Type* sig, const char* name) {
    fputs(fnptr_c_spelling(sig, name ? name : ""), gen->output);
}

/* #2651: the C spelling of a typed fn pointer, the one every declarator,
 * struct field and call-site cast uses: `R (*name)(T1, T2)`, `R (*)(T1,
 * T2)` for an empty name, and the cast's `R(*)(T1, T2)` for NULL. A
 * parameter that is itself a typed fn pointer is spelled out the same way,
 * as a definition with that parameter declares it, so a function passed for
 * it has the very type the pointer names: spelled `void*`, `meta(relay, w)`
 * passed `relay` to an incompatible pointer type. A fn-pointer result stays
 * `void*`, which is how a function returning one is declared. */
const char* fnptr_c_spelling(Type* sig, const char* name) {
    /* As long as it is (#3574): 1024 bytes cut the spelling of a pointer
     * of many or long parameter types, and the C did not compile. */
    CgText b = {NULL, 0, 0};
    const char* ret_c = (sig && sig->return_type) ? get_c_type(sig->return_type) : "void";
    cg_text_put(&b, ret_c);
    cg_text_put(&b, name ? " (*" : "(*");
    if (name) cg_text_put(&b, name);
    cg_text_put(&b, ")(");
    if (sig && sig->param_count > 0 && sig->param_types) {
        for (int i = 0; i < sig->param_count; i++) {
            Type* p = sig->param_types[i];
            if (i > 0) cg_text_put(&b, ", ");
            cg_text_put(&b, is_fnptr_type(p) ? fnptr_c_spelling(p, NULL) : get_c_type(p));
        }
    } else {
        cg_text_put(&b, "void");
    }
    cg_text_put(&b, ")");
    const char* spelled = cg_intern_n(b.s, b.len);
    free(b.s);
    return spelled;
}

/* True for a parameter/local whose declared type is a typed C function
 * pointer (`fn(...)->R`), the shape #750 emits specially. */
int is_fnptr_type(Type* t) {
    return t && t->kind == TYPE_FUNCTION && t->is_fnptr;
}

// Generate a default return value for pattern match failures
// This outputs a sentinel value that indicates "no match" for this clause
void generate_default_return_value(CodeGenerator* gen, Type* type) {
    if (!type) {
        fprintf(gen->output, "0");
        return;
    }
    switch (type->kind) {
        case TYPE_INT:
            fprintf(gen->output, "0");
            break;
        case TYPE_FLOAT:
            fprintf(gen->output, "0.0");
            break;
        case TYPE_LONGDOUBLE:
            fprintf(gen->output, "0.0L");
            break;
        case TYPE_STRING:
            fprintf(gen->output, "\"\"");
            break;
        case TYPE_BOOL:
            fprintf(gen->output, "0");
            break;
        case TYPE_VOID:
            // For void functions, just return without value
            // The caller should handle this - output nothing
            break;
        case TYPE_PTR:
            fprintf(gen->output, "NULL");
            break;
        default:
            fprintf(gen->output, "0");
            break;
    }
}

// Check if an AST subtree contains any return statements
static int has_return_statement(ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_RETURN_STATEMENT) return 1;
    for (int i = 0; i < node->child_count; i++) {
        if (has_return_statement(node->children[i])) return 1;
    }
    return 0;
}

/* ---- main(): one emitter for the executable and the library entry ----
 *
 * A program's main() runs in three parts, and every build that keeps it
 * emits the same three:
 *
 *   prologue  console/args/sandbox setup, and the scheduler started when
 *             the program runs one (emit_main_prologue)
 *   body      main()'s statements; a `return` stores main_exit_ret and
 *             jumps to main_exit (emit_main_body)
 *   epilogue  drain and join the scheduler, then the message-pool report
 *             (emit_main_epilogue)
 *
 * --emit=exe puts all three in `int main(int argc, char** argv)`, in that
 * order, with main()'s own defers last, as it always has.
 *
 * --emit=lib (and staticlib / obj / csrc, which share its codegen) splits
 * them across two exported functions, so a host that loads the program as a
 * library can run its entry point and later stop it:
 *
 *   int  aether_main(int argc, char** argv)   prologue + body, then returns
 *                                             main()'s int result (0 when it
 *                                             returns nothing); actors keep
 *                                             running.
 *   void aether_main_exit(void)               the epilogue.
 *
 * The one ordering difference is main()'s defers (an explicit `defer` and
 * the automatic frees of its local strings/sequences): they belong to
 * aether_main's stack frame, so they run when aether_main returns, where an
 * executable runs them after the scheduler has drained. Nothing else
 * differs: the same calls, from the same code, in the same order.
 *
 * aether_main is not re-entrant: a second call before aether_main_exit is
 * rejected (a message on stderr, -1, nothing run). aether_main_exit with no
 * aether_main running is a no-op, so it is idempotent; after it, aether_main
 * may run again on a fresh scheduler (an Android activity recreated in the
 * same process). Both are to be called from one thread, the host's main or
 * UI thread. --emit=both keeps only the executable's main(): emitting the
 * body twice would emit its closures twice. */

/* Does the program run the scheduler: it has actors, or a binary library it
 * imports does (#2297). main() then initializes it, and drains and joins it
 * on the way out, so the library's in-flight messages are delivered before
 * the program exits. */
static int main_runs_scheduler(CodeGenerator* gen) {
    return gen->actor_count > 0 || gen->lib_actors;
}

/* Reset the per-function codegen state for main()'s C function and open its
 * scope. Common to `main` and `aether_main`. */
static void begin_main_c_function(CodeGenerator* gen) {
    indent(gen);
    clear_declared_vars(gen);  // Reset for main function
    clear_fnptr_locals(gen);
    clear_heap_string_vars(gen);
    clear_captured_string_params(gen);   /* #2499: a parameter set is per body */
    clear_try_clobbered_vars(gen);  /* Issue #501 follow-up */
    // Reset defer state for main function and enter scope
    gen->defer_count = 0;
    gen->scope_depth = 0;
    enter_scope(gen);
}

static int program_has_try(const ASTNode* n) {
    if (!n) return 0;
    if (n->type == AST_TRY_STATEMENT) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (program_has_try(n->children[i])) return 1;
    return 0;
}

static void emit_main_prologue(CodeGenerator* gen, int runs_scheduler, int needs_main_exit) {
    // On Windows: UTF-8 console code pages so programs can print Unicode,
    // and stdout/stderr in binary mode so printf does not translate every
    // "\n" into "\r\n" on the way to a redirected file (Aether programs
    // emit explicit "\n" terminators; the CRT translation made byte-exact
    // output comparisons, and binary data piped through stdout,
    // unreliable). The runtime does it, so the program's C needs no
    // <windows.h> (#2673).
    print_line(gen, "#ifdef _WIN32");
    print_line(gen, "aether_console_init();");
    print_line(gen, "#endif");
    // Initialize command-line arguments
    print_line(gen, "aether_args_init(argc, argv);");
    // Opt-in OS-enforced sandbox: if AETHER_CAPSICUM=1 (FreeBSD), enter
    // capability mode here — after rtld has loaded every shared library,
    // before any user code or file/socket access. No-op otherwise.
    print_line(gen, "aether_capsicum_autosandbox();");
    // AETHER_CATCH_SIGNALS=1 for a `try`. The threaded scheduler installs the
    // handlers too, for actors (doing it twice is harmless); a program with
    // no actors, or on the cooperative one, has only this. A program with a
    // `try` links the panic frames already.
    if (program_has_try(gen->program)) {
        print_line(gen, "aether_panic_install_signal_handlers();");
    }
    // main_exit_ret and main_exit: label are needed when actors exist
    // (scheduler cleanup) or when main() contains return statements.
    if (needs_main_exit) {
        print_line(gen, "int main_exit_ret = 0;");
    }
    print_line(gen, "");

    // Initialize scheduler with recommended core count if actors were defined
    if (runs_scheduler) {
        print_line(gen, "// Initialize Aether runtime with auto-detected optimizations");
        print_line(gen, "// TIER 1 (always-on): Actor pooling, Direct send, Adaptive batching");
        print_line(gen, "// TIER 2 (auto-detect): SIMD (if AVX2/NEON), MWAIT (if supported)");
        print_line(gen, "int num_cores = cpu_recommend_cores();");
        print_line(gen, "scheduler_init(num_cores);  // Auto-detects hardware capabilities");
        /* #1333: hand the runtime the message-id to name mapping. The runtime
         * only ever sees the integer id, so without this a trace reads as bare
         * ordinals. Emitted inside the AETHER_TRACE guard so a normal build
         * carries neither the table nor the call. */
        emit_trace_message_name_table(gen);
        print_line(gen, "");
        /* #3375: the runtime prints the configuration when AETHER_VERBOSE
         * is in the environment; a program compiled with -DAETHER_VERBOSE
         * asks too, and it is printed once either way. */
        print_line(gen, "#ifdef AETHER_VERBOSE");
        print_line(gen, "aether_print_config_once();");
        print_line(gen, "#endif");
        print_line(gen, "");
        print_line(gen, "scheduler_start();");
        print_line(gen, "aether_core_id_set(-1);  // Main thread is not a scheduler thread");
        print_line(gen, "");
    }
}

static void emit_main_body(CodeGenerator* gen, ASTNode* main) {
    if (main->child_count > 0) {
        gen->in_main_function = 1;
        // Publish main's promoted-captures set so var decls malloc
        // heap cells and reads/writes dereference.
        char** prev_promoted = gen->current_promoted_captures;
        int prev_promoted_count = gen->current_promoted_capture_count;
        get_promoted_names_for_func(gen, "main",
            &gen->current_promoted_captures, &gen->current_promoted_capture_count);
        // Issue #405: hoist every string variable in main() to
        // function-entry scope so it is visible across every nesting
        // depth. Mirror of the call in
        // codegen_func.c::generate_function_definition.
        if (main->children[0] && main->children[0]->type == AST_BLOCK) {
            /* #2029: same pre-pass the regular-function path runs (#278),
             * and in the same position -- before hoist_heap_string_trackers,
             * which skips the names this one has already declared. A name
             * first assigned inside an if-arm and read after the if needs
             * a declaration at this scope, in main() as anywhere else. */
            gen->hoist_scope_body = main->children[0];
            /* Issue #501 follow-up: mark try-clobbered vars in main()
             * so the `volatile` prefix is applied at decl sites for
             * locals modified inside a try body, the hoisted ones
             * included (#2690). */
            mark_try_clobbered_vars(gen, main->children[0]);
            hoist_if_branch_vars(gen, main->children[0]);
            hoist_heap_string_trackers(gen, main->children[0]);
            hoist_opt_string_locals(gen, main->children[0]);
            /* Mirror the regular-function path in
             * codegen_func.c::generate_function_definition: push a
             * function-exit release for every hoisted string local,
             * so what main() holds at its tail is released at exit. */
            push_heap_string_exit_free_defers(gen, main->children[0]);
            hoist_owned_locals(gen, main->children[0]);   /* #3142 */
        }
        generate_statement(gen, main->children[0]);
        gen->current_promoted_captures = prev_promoted;
        gen->current_promoted_capture_count = prev_promoted_count;
        gen->in_main_function = 0;
    }
}

static void emit_main_epilogue(CodeGenerator* gen, int runs_scheduler) {
    if (!runs_scheduler) return;
    print_line(gen, "");
    print_line(gen, "// Wait for quiescence, stop scheduler threads, and join them");
    print_line(gen, "scheduler_shutdown();");
    /* #3374: no message pool statistics after it. There is no pool; its
     * counters were never incremented, so the block never printed. */
    print_line(gen, "");
}

/* #2804: an actor's spawn_<Actor> is API (a host embedding the program
 * calls it, through the header --emit-header writes), so a function of the
 * program with that name is an error naming the actor, not two definitions
 * of one symbol in the generated C. Every other generated helper is in the
 * reserved _aether_ namespace. */
static void report_actor_spawn_collisions(ASTNode* program) {
    for (int i = 0; program && i < program->child_count; i++) {
        ASTNode* a = program->children[i];
        if (!a || a->type != AST_ACTOR_DEFINITION || !a->value) continue;
        const char* spawn = cg_internf("spawn_%s", a->value);
        for (int j = 0; j < program->child_count; j++) {
            ASTNode* fn = program->children[j];
            if (fn && fn->type == AST_EXPORT_STATEMENT && fn->child_count > 0) fn = fn->children[0];
            if (!fn || fn->type != AST_FUNCTION_DEFINITION || !fn->value || fn->is_imported ||
                strcmp(fn->value, spawn) != 0) continue;
            const char* msg = "";
            msg = aether_internf(
                     "function '%.200s' takes the name of the spawn function of actor '%.200s'",
                     fn->value, a->value);
            AetherError e = {NULL, NULL, fn->line, fn->column, msg,
                             "rename the function: spawn_<Actor> is what a C host calls to start the actor",
                             NULL, AETHER_ERR_NONE};
            aether_error_report(&e);
        }
    }
}

/* --emit=lib reserves aether_main and aether_main_exit for a program that
 * defines main(). A top-level function whose own export would take one of
 * those names (`main_exit` exports as aether_main_exit) is a compile error,
 * rather than two definitions of one symbol in the generated C or one
 * silently shadowing the other in the library. Returns 1 when one was
 * reported. */
static int report_lib_main_name_collisions(CodeGenerator* gen, ASTNode* program) {
    int collided = 0;
    for (int i = 0; program && i < program->child_count; i++) {
        ASTNode* fn = program->children[i];
        if (fn && fn->type == AST_EXPORT_STATEMENT && fn->child_count > 0) fn = fn->children[0];
        if (!fn || fn->type != AST_FUNCTION_DEFINITION || !fn->value) continue;
        /* One export per clause set, under its set's symbol (#2665). */
        if (!lib_fn_is_export_head(program, fn)) continue;
        const char* pub_name = NULL;
        const char* pub_module = NULL;
        ASTNode* cb_def = fn_c_callback_def(gen, fn);
        const char* sym = cb_def ? c_callback_symbol(cb_def) : NULL;
        if (!sym) {
            if (!lib_fn_identity(fn, &sym, &pub_name, &pub_module)) continue;
        }
        if (strcmp(sym, "aether_main") != 0 && strcmp(sym, "aether_main_exit") != 0) continue;
        /* sym is "aether_main" or "aether_main_exit" here; the precision
         * bounds keep gcc's -Wformat-truncation provably satisfied. */
        const char* msg = "";
        msg = aether_internf(
                 "function '%.200s' would be exported as '%.32s', which --emit=lib reserves "
                 "for this program's main() (aether_main / aether_main_exit)",
                 fn->value, sym);
        AetherError e = {NULL, NULL, fn->line, fn->column, msg,
                         "rename the function, or end its name with '_' to keep it out of the library's exports",
                         NULL, AETHER_ERR_NONE};
        aether_error_report(&e);
        collided = 1;
    }
    (void)gen;
    return collided;
}

/* A library build of a program with main() also carries the executable's
 * C entry point, WEAK:
 *
 *   int main(int argc, char** argv) {
 *       int rc = aether_main(argc, argv); aether_main_exit(); return rc;
 *   }
 *
 * so ANY tool that links the object into an executable -- aeb's c.program,
 * a Makefile, a bare `cc app.o host.c` -- gets the program's entry without a
 * hand-written C main() (aeb asks/c-program-aether-source-main-entry.md: a
 * c.program whose aether_source defined main() linked with "_main"
 * undefined). A host that brings its own main() is unaffected: a strong
 * definition beats a weak one, and a shared library's main is never what a
 * process starts in. Not emitted for wasm, where emscripten runs a module's
 * main() on load and would turn a library into a program, nor for a compiler
 * without weak definitions (the host then supplies main, as before).
 *
 * Nor on Windows: a COFF weak definition is a weak external, and GNU ld (up
 * to 2.46 at least) still searched the archives for `main`, pulled
 * libmingw32.a's crtexewin.o (a strong main() that calls WinMain) and failed
 * with `undefined reference to 'WinMain'`. There the same entry is the one
 * member of libaether_main.a (runtime/windows/aether_lib_main.c), which
 * `ae cflags --libs` names first: archive semantics give exactly the weak
 * main's behaviour, with nothing left to the linker's weak externals. */
static void emit_lib_weak_main(CodeGenerator* gen) {
    print_line(gen, "");
    print_line(gen, "/* The executable's entry, for whoever links this into a program; a host's");
    print_line(gen, " * own main() wins (weak). On Windows the entry is libaether_main.a instead.");
    print_line(gen, " * See docs/emit-lib.md. */");
    print_line(gen, "#if (defined(__GNUC__) || defined(__clang__)) && !defined(__EMSCRIPTEN__) && !defined(__wasm__) && !defined(_WIN32) && !defined(AETHER_NO_LIB_MAIN)");
    print_line(gen, "__attribute__((weak)) int main(int argc, char** argv) {");
    indent(gen);
    print_line(gen, "int rc = aether_main(argc, argv);");
    print_line(gen, "aether_main_exit();");
    print_line(gen, "return rc;");
    unindent(gen);
    print_line(gen, "}");
    print_line(gen, "#endif");
}

void generate_main_function(CodeGenerator* gen, ASTNode* main) {
    if (!main || main->type != AST_MAIN_FUNCTION) return;

    /* --emit=lib without --emit=exe: no C `main`; the body becomes the
     * library's aether_main / aether_main_exit pair instead (see above). */
    int lib_entry = !gen->emit_exe && gen->emit_lib;
    if (!gen->emit_exe && !lib_entry) return;
    if (lib_entry && report_lib_main_name_collisions(gen, gen->program)) return;

    /* Track `main` as the current function so body-structural queries
     * (current_fn_body_block) can reach `main`'s body. Restored at
     * function end.
     * All other `gen->current_function` consumers gate on
     * `!gen->in_main_function` first, so a main node here is inert
     * for them. */
    ASTNode* prev_current_function = gen->current_function;
    gen->current_function = main;
    gen->current_origin_module = NULL;
    const char* prev_closure_var_scope = gen->closure_var_scope;
    gen->closure_var_scope = "main";   /* #2513 */

    int runs_scheduler = main_runs_scheduler(gen);
    int needs_main_exit = runs_scheduler || has_return_statement(main);
    gen->uses_main_exit = needs_main_exit;

    if (lib_entry) {
        print_line(gen, "");
        print_line(gen, "/* --- the program's main() as a library entry point (--emit=lib) ---");
        print_line(gen, " * aether_main runs main() with an executable's prologue and returns;");
        print_line(gen, " * aether_main_exit runs the executable's epilogue. See docs/emit-lib.md. */");
        print_line(gen, "static int _aether_main_state = 0;  /* 0 idle, 1 running, 2 exiting */");
        print_line(gen, "int aether_main(int argc, char** argv) {");
        indent(gen);
        print_line(gen, "if (_aether_main_state != 0) {");
        indent(gen);
        print_line(gen, "fprintf(stderr, \"aether_main: already running; call aether_main_exit() first\\n\");");
        print_line(gen, "return -1;");
        unindent(gen);
        print_line(gen, "}");
        print_line(gen, "_aether_main_state = 1;");
        unindent(gen);
    } else {
        /* ESP-IDF starts a firmware image by calling app_main() from its main
         * FreeRTOS task, and never calls main(). Forward to it, so the same
         * generated C builds as an ESP-IDF component with no C of the user's
         * own (see tests/esp32/). */
        print_line(gen, "#ifdef ESP_PLATFORM");
        print_line(gen, "int main(int argc, char** argv);");
        print_line(gen, "void app_main(void) { static char* argv[] = { \"aether\", 0 }; (void)main(1, argv); }");
        print_line(gen, "#endif");
        print_line(gen, "int main(int argc, char** argv) {");
    }
    begin_main_c_function(gen);
    emit_main_prologue(gen, runs_scheduler, needs_main_exit);
    emit_main_body(gen, main);

    // All return paths in main() jump here via goto main_exit. Only emit the
    // label if a goto was actually written to it: a main with actors and no
    // `return` needs main_exit_ret but not the label, and an unused label is
    // -Wunused-label under -Wall.
    if (needs_main_exit && gen->main_exit_targeted) {
        print_line(gen, "main_exit:");
    }
    // The executable drains the scheduler here; a library leaves it running
    // for the host, which calls aether_main_exit when it is done.
    if (!lib_entry) emit_main_epilogue(gen, runs_scheduler);

    // Emit main function defers before return
    exit_scope(gen);

    /* aether_main_status: a 0 from main() is not a success when the
     * program noted a failure on the way (std.spec's run_summary with a
     * failing suite whose verdict main() dropped). */
    if (needs_main_exit) {
        print_line(gen, "return aether_main_status(main_exit_ret);");
    } else {
        print_line(gen, "return aether_main_status(0);");
    }
    unindent(gen);
    print_line(gen, "}");

    if (lib_entry) {
        print_line(gen, "");
        print_line(gen, "void aether_main_exit(void) {");
        indent(gen);
        print_line(gen, "if (_aether_main_state != 1) return;");
        print_line(gen, "_aether_main_state = 2;");
        emit_main_epilogue(gen, runs_scheduler);
        print_line(gen, "_aether_main_state = 0;");
        unindent(gen);
        print_line(gen, "}");
        emit_lib_weak_main(gen);
    }
    gen->current_function = prev_current_function;
    gen->closure_var_scope = prev_closure_var_scope;
}

/* Recursively find the first `reply <Msg> { ... }` message-constructor name
 * in a receive-arm body subtree. A reply may be nested in if/else, while,
 * or match branches — not just at the top level (#736) — so the
 * request->reply type map pre-pass must DESCEND, not only scan direct
 * children. Without this, a branched reply leaves the request unmapped and
 * the `?` ask reads a garbage reply slot. Does not descend into nested
 * function/actor/builder/closure definitions, whose replies (if any) belong
 * to a different receive scope. */

// #976: a value identifier that is a C reserved keyword (`short`, `int`,
// `char`, `default`, …) is a valid Aether identifier but an invalid C one, so
// emitting it verbatim breaks the C compile even though `ae check` passed.
// The same holds for a Windows SDK name and for a macro the prelude's headers
// define (`stdout`, `errno`, `EOF`), which the preprocessor rewrites; all
// three are renamed here, except a name the program deliberately imports
// from C with `extern const ... @c_import`.
// Rather than thread the mangler through the ~100 codegen sites that emit a
// variable's name (declarations, references, params, and derived temporaries
// like `<name>_len`), rewrite the name
// ONCE on the AST before codegen: every site then reads the already-safe name
// and stays consistent by construction.
//
// Rewritten node types, grouped by namespace — each namespace's declaration,
// initializer, reference, and pattern all read `->value`, so renaming every
// member of the group keeps that namespace internally consistent:
//   values — AST_IDENTIFIER (reads, assignment/destructure lvalues),
//            AST_VARIABLE_DECLARATION (locals, for-loop vars, params),
//            AST_PATTERN_VARIABLE (match bindings, pattern params),
//            AST_COMPOUND_ASSIGNMENT (`x += 1`, target in ->value),
//            AST_CLOSURE_PARAM (closure parameters)
//   fields — AST_STRUCT_FIELD / AST_MESSAGE_FIELD (declarations),
//            AST_ASSIGNMENT (struct/message constructor field — the parser
//              builds every AST_ASSIGNMENT as a constructor field-init; a
//              plain reassignment is an AST_VARIABLE_DECLARATION, so this node
//              type always carries a field name, never an lvalue),
//            AST_FIELD_INIT (the other constructor field-init shape),
//            AST_PATTERN_FIELD (receive-pattern field bindings),
//            AST_MEMBER_ACCESS (field reads `x.field`)
// Function names live on AST_FUNCTION_CALL->value / the function node and go
// through safe_c_name at emission with the same `ae_` prefix, so a keyword
// used as a function stays consistent too. AST_SUM_TYPE_DEF's children are
// variant TYPE names, not values, so its subtree is skipped. Module-qualified
// and method calls are folded to AST_FUNCTION_CALL during parsing, so by
// codegen an AST_MEMBER_ACCESS is a genuine field read (its non-keyword
// property accessors — durations, optionals — never match is_c_keyword).
/* The names the program imports from C with `extern const NAME: T @c_import`.
 * Such a name is the C macro itself, emitted verbatim at every use, so it
 * must keep its C spelling even when it is on one of the lists the pass
 * below renames: `extern const EOF: int @c_import` reads <stdio.h>'s EOF. */
static void collect_c_import_consts(ASTNode* node, StrMap* names) {
    if (!node) return;
    if (node->type == AST_CONST_DECLARATION && node->annotation &&
        strcmp(node->annotation, "c_import_const") == 0 && node->value)
        strmap_put(names, node->value, NULL);
    for (int i = 0; i < node->child_count; i++) collect_c_import_consts(node->children[i], names);
}

/* `prefix` then `name`, the new spelling of a renamed identifier, in memory
 * the caller owns. Of any length (#2538): a 280-byte buffer cut a long name,
 * so two functions that shared their first 277 bytes became one C name, and
 * renamed references no longer matched the definition. Out of memory ends
 * the compile, as aether_xrealloc does. */
static char* prefixed_name(const char* prefix, const char* name) {
    size_t pl = strlen(prefix), nl = strlen(name);
    char* s = (char*)aether_xrealloc(NULL, pl + nl + 1);
    memcpy(s, prefix, pl);
    memcpy(s + pl, name, nl + 1);
    return s;
}

/* The C name mangle_value_idents_in gives a value spelled `name`. For a
 * name kept outside the tree it renames, such as a quote's capture list,
 * which was built before the rename and still holds the spelling written. */
const char* mangled_value_name(ASTNode* program, const char* name) {
    if (!name) return name;
    if (!is_c_keyword(name) && !is_winapi_reserved_name(name) && !is_c_header_macro_name(name))
        return name;
    StrMap c_consts = {0};
    collect_c_import_consts(program, &c_consts);
    int imported = strmap_has(&c_consts, name);
    strmap_free(&c_consts);
    return imported ? name : cg_internf("ae_%s", name);
}

static void mangle_value_idents_in(ASTNode* node, const StrMap* c_consts) {
    if (!node) return;
    switch (node->type) {
        case AST_IDENTIFIER:
        case AST_VARIABLE_DECLARATION:
        case AST_PATTERN_VARIABLE:
        /* #2738: a compound assignment names its target in ->value; left
         * out, `short += 2` wrote a bare `short` while the declaration
         * became `ae_short`. A closure parameter binds one: left out, its
         * body's reads were renamed and it was not, so beside an outer
         * local `short` the closure took them for a capture of that local
         * and declared `ae_short` twice. */
        case AST_COMPOUND_ASSIGNMENT:
        case AST_CLOSURE_PARAM:
        case AST_STRUCT_FIELD:
        case AST_MESSAGE_FIELD:
        case AST_ASSIGNMENT:
        case AST_FIELD_INIT:
        case AST_PATTERN_FIELD:
        case AST_MEMBER_ACCESS:
        case AST_CONST_DECLARATION:
            if (node->value && (is_c_keyword(node->value) ||
                                is_winapi_reserved_name(node->value) ||
                                is_c_header_macro_name(node->value)) &&
                !strmap_has(c_consts, node->value)) {
                char* renamed = prefixed_name("ae_", node->value);
                free(node->value);
                node->value = renamed;
            }
            break;
        default:
            break;
    }
    if (node->type == AST_SUM_TYPE_DEF) return;  // children are type names
    for (int i = 0; i < node->child_count; i++) {
        mangle_value_idents_in(node->children[i], c_consts);
    }
}

/* `e as T` from a string to a string (into or out of `type Tag = distinct
 * string`) renames a type the checker has already enforced: in C it is the
 * operand's own pointer. Codegen decides who owns a string from the shape of
 * the expression that yields it (a local, a field read, a call, a literal),
 * so the cast is removed before any pass reads the tree, leaving the operand
 * to be seen as it is. Kept, it hid that shape from every one of them: `t =
 * x as Tag` borrowed the local x where `t = x` copies or moves it, so a
 * function returning t returned the buffer its exit freed, and `return
 * language(tag) as Tag` was not seen to hand over the call's result, so
 * every caller of std.language's base() leaked it. */
void erase_string_retype_casts(ASTNode* node) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++) {
        ASTNode* c = node->children[i];
        /* A C spelling (`cstring` is `char*`) is a real C cast: kept. */
        while (c && c->type == AST_VALUE_CAST && c->child_count == 1 && c->children[0] &&
               c->node_type && c->node_type->kind == TYPE_STRING && !c->node_type->c_alias &&
               c->children[0]->node_type && c->children[0]->node_type->kind == TYPE_STRING &&
               !c->children[0]->node_type->c_alias) {
            ASTNode* operand = c->children[0];
            c->child_count = 0;
            free_ast_node(c);
            c = operand;
        }
        node->children[i] = c;
        erase_string_retype_casts(c);
    }
}

static void mangle_keyword_value_idents(ASTNode* program) {
    /* Collected once: asked per name, each a walk of the whole program. */
    StrMap c_consts = {0};
    collect_c_import_consts(program, &c_consts);
    mangle_value_idents_in(program, &c_consts);
    strmap_free(&c_consts);
}

/* A module-level `var` or `const` of the program's own is a file-scope C
 * name, beside the C library's: one spelled like a libc function
 * (is_c_reserved_word: `index`, `clock`, `remove`) was emitted as `static int
 * index`, which C refused beside <strings.h>'s index(), so the program did
 * not build. A module's are prefixed with the module's name when merged; a
 * function's local of the name is in a scope of its own, and keeps its
 * spelling. So only the program's own: renamed `ae_<name>` where it is
 * declared and at every value node of the name in the program's own
 * definitions, a local of the name included (renamed alike, C's scoping
 * keeps them apart as before). Fields, struct literals' field names and
 * calls keep theirs. */
static void rename_global_value_idents(ASTNode* node, const StrMap* names) {
    if (!node) return;
    switch (node->type) {
        case AST_IDENTIFIER:
        case AST_VARIABLE_DECLARATION:
        case AST_PATTERN_VARIABLE:
        case AST_COMPOUND_ASSIGNMENT:
        case AST_CLOSURE_PARAM: {
            const char* to = node->value ? (const char*)strmap_get(names, node->value) : NULL;
            if (to) {
                free(node->value);
                node->value = strdup(to);
            }
            break;
        }
        default:
            break;
    }
    if (node->type == AST_SUM_TYPE_DEF) return;  // children are type names
    for (int i = 0; i < node->child_count; i++) rename_global_value_idents(node->children[i], names);
}

static void mangle_libc_named_globals(ASTNode* program) {
    StrMap names;
    strmap_init(&names);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* d = program->children[i];
        if (d && d->type == AST_EXPORT_STATEMENT && d->child_count > 0) d = d->children[0];
        if (!d || d->type != AST_CONST_DECLARATION || !d->value || d->origin_module) continue;
        if (d->annotation && strcmp(d->annotation, "c_import_const") == 0) continue;
        if (!is_c_reserved_word(d->value) || strmap_has(&names, d->value)) continue;
        strmap_put(&names, d->value, prefixed_name("ae_", d->value));
    }
    if (strmap_count(&names) > 0) {
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* d = program->children[i];
            if (!d || d->origin_module) continue;
            if (d->type == AST_EXPORT_STATEMENT && d->child_count > 0 && d->children[0] &&
                d->children[0]->origin_module)
                continue;
            if (d->type == AST_CONST_DECLARATION && d->value && strmap_has(&names, d->value)) {
                char* to = strdup((const char*)strmap_get(&names, d->value));
                free(d->value);
                d->value = to;
            }
            rename_global_value_idents(d, &names);
        }
    }
    for (int i = 0; i < strmap_count(&names); i++) free((void*)strmap_value_at(&names, i));
    strmap_free(&names);
}

/* #2683: a local's scope starts after its initializer. In
 *
 *     helper = helper() + 1
 *
 * the call is the function `helper`, and from this binding on `helper` is the
 * local, as `ae check` resolves it; so is any earlier reference in the body,
 * a function value passed before the binding, say. C puts a declaration in
 * scope inside its own initializer, so `int helper = helper() + 1;` called
 * the int ("called object 'helper' is not a function"), and a local hoisted
 * ahead of its binding hid the function from every earlier reference too.
 * Such a local is given a C name of its own, `ae_local_<name>`, from its
 * first binding to the end of the body: every value node of that name after
 * it (reads, writes, a compound assignment, a closure parameter or pattern
 * variable that rebinds it, a call through it when it holds a closure).
 *
 * Only when a reference the function could own comes first, in source order,
 * so every other local keeps its spelling, and a loop's local read before
 * the binding the previous pass made (no function of its name) never counts.
 * "Could own" errs wide among the program's functions and externs: the
 * reference's own name, the `<module>_<name>` C name of a dotted call
 * (`list.size` is `list_size`), the part after the dot, and the C symbol of
 * an `@extern` of any of those. A rename that was not needed changes nothing
 * a program can see. A write to a module variable or an actor's state is
 * not a local, and keeps its name. Both walks visit a node's children before
 * the node, so a binding's initializer comes before the binding. */
/* A set of names in insertion order, hashed (#3499): a list scanned per
 * reference made this pass grow with the square of the program, since
 * every reference is checked against every function. */
typedef StrMap NameSet;

static int nameset_has(const NameSet* s, const char* name) {
    return name && strmap_has(s, name);
}

static void nameset_add(NameSet* s, const char* name) {
    if (!name || !name[0] || strmap_has(s, name)) return;
    strmap_put(s, name, NULL);
}

static void nameset_free(NameSet* s) {
    strmap_free(s);
}

static int is_value_name_node(const ASTNode* n) {
    return n->type == AST_IDENTIFIER || n->type == AST_VARIABLE_DECLARATION ||
           n->type == AST_PATTERN_VARIABLE || n->type == AST_COMPOUND_ASSIGNMENT ||
           n->type == AST_CLOSURE_PARAM;
}

static int is_binding_node(const ASTNode* n) {
    return n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE ||
           n->type == AST_CLOSURE_PARAM;
}

/* The functions a reference could name: the program's functions, and the
 * externs the generated C declares (the program's own and its imports',
 * as the extern declarations below emit them). */
typedef struct {
    NameSet names;      /* every function and extern, by its Aether name */
    StrMap externs;     /* the first extern of each name */
} ShadowFns;

static void shadow_fns_add_extern(ShadowFns* f, ASTNode* ext) {
    if (!ext || !ext->value) return;
    nameset_add(&f->names, ext->value);
    if (!strmap_has(&f->externs, ext->value)) strmap_put(&f->externs, ext->value, ext);
}

static void shadow_fns_free(ShadowFns* f) {
    nameset_free(&f->names);
    strmap_free(&f->externs);
}

/* The extern named `name`, or NULL. */
static ASTNode* shadow_fns_extern(const ShadowFns* f, const char* name) {
    return name ? (ASTNode*)strmap_get(&f->externs, name) : NULL;
}

/* Every C spelling a reference to `v` could have that names one of `fns`,
 * into `out`. A name that is no function, a local of a loop read before the
 * binding the previous pass made, is not one a function could own. */
static void add_c_spellings(const ShadowFns* fns, NameSet* out, const char* v) {
    const char* forms[3];
    int nf = 0;
    forms[nf++] = v;
    forms[nf++] = codegen_normalise_callee(v);
    const char* dot = strrchr(v, '.');
    if (dot && dot[1]) forms[nf++] = dot + 1;
    for (int i = 0; i < nf; i++) {
        if (!nameset_has(&fns->names, forms[i])) continue;
        nameset_add(out, forms[i]);
        ASTNode* ext = shadow_fns_extern(fns, forms[i]);
        const char* sym = ext ? extern_c_symbol(ext) : NULL;
        if (sym) nameset_add(out, sym);
    }
}

typedef struct {
    const ShadowFns* fns;
    const NameSet* fixed;   /* module vars, an actor's state: never locals */
    NameSet seen;           /* names bound so far */
    NameSet early;          /* C spellings of references made before their name was bound */
    NameSet renamed;        /* locals to rename */
} LocalShadowScan;

static void scan_local_shadows(ASTNode* node, LocalShadowScan* s) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++) scan_local_shadows(node->children[i], s);
    if (!node->value) return;
    if ((node->type == AST_FUNCTION_CALL || node->type == AST_IDENTIFIER) &&
        !nameset_has(&s->seen, node->value)) {
        add_c_spellings(s->fns, &s->early, node->value);
    }
    if (is_binding_node(node)) {
        if (node->type == AST_VARIABLE_DECLARATION && !nameset_has(&s->seen, node->value) &&
            nameset_has(&s->early, node->value) && !nameset_has(s->fixed, node->value)) {
            nameset_add(&s->renamed, node->value);
        }
        nameset_add(&s->seen, node->value);
    }
}

/* Rename `from` to `to` in every value node after the first binding of
 * `from`, and in calls through it. `*active` turns on at that binding,
 * after its initializer.
 *
 * A closure's own local is its own (#3872): a binding in a closure body
 * turns the rename on to the end of that closure only, so after it the name
 * is the function's again, as `ae check` resolves it. A local of the
 * function bound before the closure is renamed inside it too, captured.
 * A trailing block runs in line, and its locals are the function's. */
static void rename_local_after_binding(ASTNode* node, const char* from, const char* to,
                                       int* active) {
    if (!node) return;
    if (node->type == AST_CLOSURE && !(node->value && strcmp(node->value, "trailing") == 0)) {
        int inner = *active;
        for (int i = 0; i < node->child_count; i++)
            rename_local_after_binding(node->children[i], from, to, &inner);
        return;
    }
    for (int i = 0; i < node->child_count; i++)
        rename_local_after_binding(node->children[i], from, to, active);
    if (!node->value || strcmp(node->value, from) != 0) return;
    if (!*active) {
        if (node->type != AST_VARIABLE_DECLARATION) return;
        *active = 1;
    } else if (!is_value_name_node(node) && node->type != AST_FUNCTION_CALL) {
        return;
    }
    free(node->value);
    node->value = prefixed_name("", to);
}

static void rename_locals_shadowing_functions_in(ASTNode* scope, const ShadowFns* fns,
                                                 const NameSet* fixed) {
    LocalShadowScan s = {fns, fixed, {0}, {0}, {0}};
    scan_local_shadows(scope, &s);
    for (int i = 0; i < strmap_count(&s.renamed); i++) {
        const char* from = strmap_key_at(&s.renamed, i);
        char* to = prefixed_name("ae_local_", from);
        int active = 0;
        rename_local_after_binding(scope, from, to, &active);
        free(to);
    }
    nameset_free(&s.seen);
    nameset_free(&s.early);
    nameset_free(&s.renamed);
}

/* A local named like a type the generated C declares by that name: a
 * struct, a message, an actor, an enum, a sum type, a bitstruct. From its
 * binding on, the name is the local, as `ae check` resolves it, but C
 * puts the variable in scope over the typedef, so a later declaration or
 * compound literal of the type (`Other o = (Other){...}` for `o = Other {
 * q: "x" }`, or a local of the type a call returns) named the variable:
 * gcc "must use 'struct' tag to refer to type 'Other'", "expected ';'".
 * Such a local is given the C name `ae_local_<name>` from its first binding
 * to the end of the body, as a local shadowing a function is (above); a
 * reference before the binding is the type's, and keeps its spelling. A
 * module variable and an actor's state are no locals and keep theirs.
 *
 * A local or parameter named like the C name of an extern, or of an imported
 * module's function, hides that function the same way (#4200): the body still
 * reaches it by another name, `math.floor` for `floor`, `geo.top` for
 * `geo_top`, an `@extern("cbrt") root3` for `cbrt`, and C called the
 * variable ("called object 'floor' is not a function"). So does one named
 * like a module's constant or var, or an enum's member: `geo.LIMIT` read the
 * parameter `geo_LIMIT`. A reference the checker lowered from such a
 * qualified name is marked `member_of:` and is never the local's. */
static int is_lowered_member(const ASTNode* n) {
    static const char marker[] = "member_of:";
    const char* a = n->type == AST_IDENTIFIER ? n->annotation : NULL;
    for (const char* p = a; p && (p = strstr(p, marker)) != NULL; p++)
        if (p == a || p[-1] == ';') return 1;
    return 0;
}

static int binds_type_shadow(const ASTNode* n) {
    return n->type == AST_VARIABLE_DECLARATION || n->type == AST_PATTERN_VARIABLE;
}

static void rename_locals_shadowing_types_in(ASTNode* node, const NameSet* types,
                                             const NameSet* fixed, NameSet* found) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++)
        rename_locals_shadowing_types_in(node->children[i], types, fixed, found);
    /* A parameter is one whatever module variable has its name. */
    if (binds_type_shadow(node) && node->value && nameset_has(types, node->value) &&
        (node->type == AST_PATTERN_VARIABLE || !nameset_has(fixed, node->value)))
        nameset_add(found, node->value);
}

/* Rename `from` to `to` in every value node from the first binding of
 * `from` on (a parameter, a local, a pattern variable). Not in a call: a
 * call of the type's name is the type's (an actor's constructor), and one of
 * an extern's name the extern's, unless the checker found it goes through
 * the local, a C function pointer. */
static void rename_type_local_after_binding(ASTNode* node, const char* from, const char* to,
                                            int* active) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++)
        rename_type_local_after_binding(node->children[i], from, to, active);
    if (!node->value || strcmp(node->value, from) != 0 || is_lowered_member(node)) return;
    int through_local = node->type == AST_FUNCTION_CALL && node->annotation &&
                        strcmp(node->annotation, "fnptr_local_call") == 0;
    if (!is_value_name_node(node) && !through_local) return;
    if (!*active) {
        if (!binds_type_shadow(node)) return;
        *active = 1;
    }
    free(node->value);
    node->value = prefixed_name("", to);
}

static void rename_locals_shadowing_types_scope(ASTNode* scope, const NameSet* types,
                                                const NameSet* fixed) {
    NameSet found = {0};
    rename_locals_shadowing_types_in(scope, types, fixed, &found);
    for (int i = 0; i < strmap_count(&found); i++) {
        const char* from = strmap_key_at(&found, i);
        char* to = prefixed_name("ae_local_", from);
        int active = 0;
        rename_type_local_after_binding(scope, from, to, &active);
        free(to);
    }
    nameset_free(&found);
}

static void add_extern_c_name(NameSet* names, const ASTNode* ext) {
    const char* sym = extern_c_symbol(ext);
    nameset_add(names, sym ? sym : ext->value);
}

static void rename_locals_shadowing_types(ASTNode* program) {
    if (!program) return;
    NameSet types = {0};
    NameSet globals = {0};
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c || !c->value) continue;
        switch (c->type) {
            case AST_ENUM_DEFINITION:
                for (int j = 0; j < c->child_count; j++) {
                    if (!c->children[j] || !c->children[j]->value) continue;
                    nameset_add(&types, cg_internf("%s_%s", c->value, c->children[j]->value));
                }
                nameset_add(&types, c->value);
                break;
            case AST_STRUCT_DEFINITION: case AST_MESSAGE_DEFINITION:
            case AST_ACTOR_DEFINITION:
            case AST_SUM_TYPE_DEF: case AST_BITSTRUCT_DEFINITION:
                nameset_add(&types, c->value);
                break;
            case AST_VARIABLE_DECLARATION: case AST_CONST_DECLARATION:
                nameset_add(&globals, c->value);
                if (c->origin_module) nameset_add(&types, c->value);
                break;
            case AST_EXTERN_FUNCTION:
                add_extern_c_name(&types, c);
                break;
            case AST_FUNCTION_DEFINITION: case AST_BUILDER_FUNCTION:
                if (c->is_imported) nameset_add(&types, c->value);
                break;
            case AST_IMPORT_STATEMENT: {
                AetherModule* mod = module_find(c->value);
                for (int j = 0; mod && mod->ast && j < mod->ast->child_count; j++) {
                    const ASTNode* d = mod->ast->children[j];
                    if (d && d->type == AST_EXTERN_FUNCTION) add_extern_c_name(&types, d);
                }
                break;
            }
            default:
                break;
        }
    }
    for (int i = 0; strmap_count(&types) > 0 && i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c) continue;
        if (c->type == AST_FUNCTION_DEFINITION || c->type == AST_MAIN_FUNCTION ||
            c->type == AST_BUILDER_FUNCTION) {
            rename_locals_shadowing_types_scope(c, &types, &globals);
        } else if (c->type == AST_ACTOR_DEFINITION) {
            NameSet fixed = {0};
            for (int g = 0; g < strmap_count(&globals); g++) nameset_add(&fixed, strmap_key_at(&globals, g));
            for (int k = 0; k < c->child_count; k++) {
                ASTNode* st = c->children[k];
                if (st && st->type == AST_STATE_DECLARATION && st->value)
                    nameset_add(&fixed, st->value);
            }
            rename_locals_shadowing_types_scope(c, &types, &fixed);
            nameset_free(&fixed);
        }
    }
    nameset_free(&types);
    nameset_free(&globals);
}

static void rename_locals_shadowing_functions(ASTNode* program) {
    if (!program) return;
    NameSet globals = {0};
    ShadowFns fns = {{0}, {0}};
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c || !c->value) continue;
        if (c->type == AST_VARIABLE_DECLARATION || c->type == AST_CONST_DECLARATION)
            nameset_add(&globals, c->value);
        else if (c->type == AST_FUNCTION_DEFINITION || c->type == AST_BUILDER_FUNCTION)
            nameset_add(&fns.names, c->value);
        else if (c->type == AST_EXTERN_FUNCTION)
            shadow_fns_add_extern(&fns, c);
        else if (c->type == AST_IMPORT_STATEMENT) {
            AetherModule* mod = module_find(c->value);
            for (int j = 0; mod && mod->ast && j < mod->ast->child_count; j++) {
                ASTNode* d = mod->ast->children[j];
                if (d && d->type == AST_EXTERN_FUNCTION) shadow_fns_add_extern(&fns, d);
            }
        }
    }
    for (int i = 0; strmap_count(&fns.names) > 0 && i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c) continue;
        if (c->type == AST_FUNCTION_DEFINITION || c->type == AST_MAIN_FUNCTION ||
            c->type == AST_BUILDER_FUNCTION) {
            rename_locals_shadowing_functions_in(c, &fns, &globals);
        } else if (c->type == AST_ACTOR_DEFINITION) {
            NameSet fixed = {0};
            for (int g = 0; g < strmap_count(&globals); g++) nameset_add(&fixed, strmap_key_at(&globals, g));
            for (int k = 0; k < c->child_count; k++) {
                ASTNode* st = c->children[k];
                if (st && st->type == AST_STATE_DECLARATION && st->value)
                    nameset_add(&fixed, st->value);
            }
            rename_locals_shadowing_functions_in(c, &fns, &fixed);
            nameset_free(&fixed);
        }
    }
    nameset_free(&globals);
    shadow_fns_free(&fns);
}

/* #2746: a heap-string binding that lives for one C block shadows a local
 * of its name: a C-style for loop's string variable (#2742), an owning
 * `catch` binding (#2333), the `some(v)` binding of a match over a
 * `string?` (#2750). Its free and the shadowed local's are both keyed by
 * the name (`if (_heap_s) aether_heap_str_free(s)`), so a `return` from
 * inside the block, which runs every exit free, freed the block's value
 * and then tested the block's flag again for the outer one: the outer
 * value leaked. Each such binding the function names anywhere else (a
 * parameter, a local, a use) is renamed, with every use inside its
 * construct, to a name of its own, before any pass reads the names, so
 * each exit free reaches its own variable and flag. A uniform rename
 * inside the construct keeps its meaning: every use there is the
 * binding's (a nested binding of the name included, renamed alike), and
 * field, argument and function names are not value names.
 *
 * A for loop's init that assigns a variable already bound there (#2734)
 * declares nothing and keeps its name.
 *
 * #2994: so is every name a `match` arm's pattern binds (`some(v)` over
 * any optional, the names of a list or a struct pattern), which is that
 * arm's own: codegen writes the value of a bound `match` in the arm's
 * block, and a binding named like the variable it is bound to took it
 * there, `v = match o { some(v) -> v  none -> 0 }` leaving `v` as it was. A
 * module variable or an actor's state of that name is no exception: the
 * arm's binding hides it from that store as it hides a local. */
static int scoped_binding_seq = 0;

static int names_value_outside(const ASTNode* node, const ASTNode* skip, const char* name) {
    if (!node || node == skip) return 0;
    if (node->value && is_value_name_node(node) && strcmp(node->value, name) == 0) return 1;
    for (int i = 0; i < node->child_count; i++)
        if (names_value_outside(node->children[i], skip, name)) return 1;
    return 0;
}

static void rename_value_names_in(ASTNode* node, const char* from, const char* to) {
    if (!node) return;
    for (int i = 0; i < node->child_count; i++) rename_value_names_in(node->children[i], from, to);
    if (node->value && is_value_name_node(node) && strcmp(node->value, from) == 0) {
        free(node->value);
        node->value = strdup(to);
    }
}

/* Renames `name`, bound by `construct`, inside it, when `scope` names it
 * outside it too. A catch clause's own value is its binding. */
static void rename_scoped_binding(ASTNode* scope, ASTNode* construct, const char* name,
                                  const NameSet* fixed) {
    if (!name || strcmp(name, "_") == 0 || nameset_has(fixed, name) ||
        !names_value_outside(scope, construct, name)) return;
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "ae_scoped%d_", scoped_binding_seq++);
    char* to = prefixed_name(prefix, name);
    char* from = strdup(name);
    rename_value_names_in(construct, from, to);
    if (construct->type == AST_CATCH_CLAUSE && construct->value &&
        strcmp(construct->value, from) == 0) {
        free(construct->value);
        construct->value = strdup(to);
    }
    free(from);
    free(to);
}

/* #2994: each name pattern `p` of a match arm binds, renamed in `arm` when
 * `scope` names it outside the arm: `some(v)` at the top, a name in a list
 * or a struct pattern (whose fields are assignments named by the field,
 * each holding its own pattern). */
static void rename_arm_pattern_bindings(ASTNode* scope, ASTNode* arm, ASTNode* p, int top) {
    static const NameSet none = {0};
    if (!p) return;
    if (p->type == AST_PATTERN_VARIABLE) {
        if (p->value && (!top || (p->annotation && strcmp(p->annotation, "some_pattern") == 0)))
            rename_scoped_binding(scope, arm, p->value, &none);
        return;
    }
    if (p->type != AST_PATTERN_LIST && p->type != AST_PATTERN_CONS &&
        p->type != AST_PATTERN_STRUCT && !(p->type == AST_ASSIGNMENT && !top))
        return;
    for (int i = 0; i < p->child_count; i++)
        rename_arm_pattern_bindings(scope, arm, p->children[i], 0);
}

static void rename_scoped_bindings_in(ASTNode* scope, ASTNode* node, const NameSet* fixed) {
    if (!node) return;
    /* Inner constructs first, so each ends with a name apart from the one
     * around it (the outer rename no longer meets the inner name). */
    for (int i = 0; i < node->child_count; i++)
        rename_scoped_bindings_in(scope, node->children[i], fixed);
    if (node->type == AST_FOR_LOOP && node->child_count > 0 && node->children[0] &&
        node->children[0]->type == AST_VARIABLE_DECLARATION && !node->children[0]->type_inferred &&
        node->children[0]->node_type && node->children[0]->node_type->kind == TYPE_STRING) {
        rename_scoped_binding(scope, node, node->children[0]->value, fixed);
    } else if (node->type == AST_CATCH_CLAUSE && node->value) {
        rename_scoped_binding(scope, node, node->value, fixed);
    } else if (node->type == AST_MATCH_STATEMENT) {
        for (int i = 1; i < node->child_count; i++) {
            ASTNode* arm = node->children[i];
            if (arm && arm->type == AST_MATCH_ARM && arm->child_count > 0)
                rename_arm_pattern_bindings(scope, arm, arm->children[0], 1);
        }
    }
}

static void rename_scoped_bindings(ASTNode* program) {
    if (!program) return;
    NameSet globals = {0};
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (c && c->value &&
            (c->type == AST_VARIABLE_DECLARATION || c->type == AST_CONST_DECLARATION))
            nameset_add(&globals, c->value);
    }
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c) continue;
        if (c->type == AST_FUNCTION_DEFINITION || c->type == AST_MAIN_FUNCTION ||
            c->type == AST_BUILDER_FUNCTION) {
            rename_scoped_bindings_in(c, c, &globals);
        } else if (c->type == AST_ACTOR_DEFINITION) {
            /* An actor's state is `self->name`, no local. */
            NameSet fixed = {0};
            for (int g = 0; g < strmap_count(&globals); g++) nameset_add(&fixed, strmap_key_at(&globals, g));
            for (int k = 0; k < c->child_count; k++) {
                ASTNode* st = c->children[k];
                if (st && st->type == AST_STATE_DECLARATION && st->value)
                    nameset_add(&fixed, st->value);
            }
            for (int k = 0; k < c->child_count; k++) {
                ASTNode* st = c->children[k];
                if (st && st->type != AST_STATE_DECLARATION)
                    rename_scoped_bindings_in(st, st, &fixed);
            }
            nameset_free(&fixed);
        }
    }
    nameset_free(&globals);
}

/* #2292: the prefix the entry program's constants are emitted under. Unlike
 * the `ae_` of a keyword mangle, it marks a constant, so a local the keyword
 * pass renames can never take a constant's C name. */
#define AE_CONST_PREFIX "ae_const_"

/* The entry program's own top-level constant `cd` (unwrapped from `export`),
 * or NULL: not an imported one (the merge already namespace-prefixed it), not
 * one a C header owns (c_import), not a module `var` (a global that bare
 * writes in function bodies reach by name). */
static ASTNode* entry_const_decl(ASTNode* child) {
    ASTNode* cd = child;
    if (cd && cd->type == AST_EXPORT_STATEMENT && cd->child_count > 0) cd = cd->children[0];
    if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value || cd->is_imported) return NULL;
    if (cd->annotation && (strcmp(cd->annotation, "c_import_const") == 0 ||
                           strcmp(cd->annotation, "global_var") == 0)) return NULL;
    return cd;
}

static void prefix_value(ASTNode* node) {
    char* renamed = prefixed_name(AE_CONST_PREFIX, node->value);
    free(node->value);
    node->value = renamed;
}

/* The entry constants renamed, by their source names. `callable[i]` marks a
 * typed fn-pointer constant, which a call names too (#2648). #3835: `index`
 * maps a name to its first position + 1, and `callable` at that position
 * says whether any constant of the name is callable: a reference was
 * compared against every constant, so renaming the references of a program
 * of N constants and N functions grew with N squared (578 ms of codegen at
 * N = 4000). */
typedef struct {
    const char** names;
    char* callable;
    int count;
    StrMap index;
} EntryConsts;

/* The first position of the entry constant `name`, -1 for none. */
static int entry_const_at(const EntryConsts* ec, const char* name) {
    return (int)(intptr_t)strmap_get(&ec->index, name) - 1;
}

/* Mark in `bound` (by each name's first position) each entry constant's
 * name that something in `node`'s subtree other than `self` may bind
 * (ast_names_without_binding), with `stamp`: the top-level declaration's
 * own, so the marks of the one before need no clearing. */
static void collect_bound_consts(const ASTNode* node, const ASTNode* self,
                                 const EntryConsts* ec, int* bound, int stamp) {
    if (!node) return;
    if (node != self && node->value && !ast_names_without_binding(node)) {
        int i = entry_const_at(ec, node->value);
        if (i >= 0) bound[i] = stamp;
    }
    for (int i = 0; i < node->child_count; i++) {
        collect_bound_consts(node->children[i], self, ec, bound, stamp);
    }
}

/* #2648: the callee `call` as the merged name of a constant it names, a
 * module's dot written as the underscore (`cbmod.CB` for `cbmod_CB`); a
 * constant's name has no dot. In `buf` when it fits, else malloc'd (the
 * caller frees what is not `buf`). */
static char* call_const_spelling(const char* call, char* buf, size_t bufsz) {
    size_t n = strlen(call);
    char* out = n < bufsz ? buf : (char*)aether_xrealloc(NULL, n + 1);
    for (size_t k = 0; k <= n; k++) out[k] = call[k] == '.' ? '_' : call[k];
    return out;
}

/* Rename each reference to an entry constant that the enclosing top-level
 * declaration does not bind (`bound` at `stamp`). A name the declaration
 * does bind (a parameter or local named like the constant, anywhere in the
 * function, its closures or its actor) is left as written, as it always
 * was: C resolves it to that binding, so no reference is ever pointed at
 * the constant that did not mean it. One lowered from `geo.LIMIT` names the
 * constant whatever is bound (#4200). */
static void rename_const_refs_in(ASTNode* node, const EntryConsts* ec, int* bound,
                                 int stamp) {
    if (!node) return;
    /* #4195: in an `ensures`, `result` is the value returned, never a
     * constant of that name. */
    int hidden = node->type == AST_ENSURES_CLAUSE ? entry_const_at(ec, "result") : -1;
    int was = hidden >= 0 ? bound[hidden] : 0;
    if (hidden >= 0) bound[hidden] = stamp;
    switch (node->type) {
        /* Identifiers here are names, not values: an export or import
         * list, a `hide`/`seal` list, a sum type's variants, the type or
         * field `sizeof`/`offsetof` measures. */
        case AST_EXPORTS_LIST:
        case AST_IMPORT_STATEMENT:
        case AST_HIDE_DIRECTIVE:
        case AST_SEAL_DIRECTIVE:
        case AST_SUM_TYPE_DEF:
        case AST_SIZEOF:
        case AST_OFFSETOF:
            return;
        default:
            break;
    }
    if (node->type == AST_IDENTIFIER && node->value) {
        int i = entry_const_at(ec, node->value);
        if (i >= 0 && (bound[i] != stamp || is_lowered_member(node))) {
            if (!node->source_name) node->source_name = strdup(node->value);
            prefix_value(node);
        }
    }
    /* #2648: `CB(i)` through a typed fn-pointer constant names it as the
     * call's own name, with no identifier for it; a module's, `cbmod.CB(21)`,
     * in the dotted form of its merged name `cbmod_CB`. */
    if (node->type == AST_FUNCTION_CALL && node->value) {
        char buf[256];
        char* spelled = call_const_spelling(node->value, buf, sizeof(buf));
        int i = entry_const_at(ec, spelled);
        if (spelled != buf) free(spelled);
        if (i >= 0 && ec->callable[i] && bound[i] != stamp) {
            char* renamed = prefixed_name(AE_CONST_PREFIX, ec->names[i]);
            if (!node->source_name) node->source_name = strdup(node->value);
            free(node->value);
            node->value = renamed;
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        rename_const_refs_in(node->children[i], ec, bound, stamp);
    }
    if (hidden >= 0) bound[hidden] = was;
}

/* #2292: the entry program's top-level constants are file-scope statics in
 * the generated C, and a header the program never asked for may own the
 * name at file scope: `const ACCEL = 4.0` collided with winuser.h's ACCEL
 * typedef, `const NEAR = 20.0` with a windef.h macro, and a POSIX header
 * could do the same with EOF. Imported constants were already safe behind
 * their module prefix. Each such constant is now emitted as
 * `ae_const_<NAME>`, with its references, so no header can collide with it
 * on any platform and no list of header names is needed.
 *
 * A reference is renamed where nothing in its top-level declaration binds
 * the name; that is where it can only mean the constant. Where something
 * does (a parameter, local, closure parameter or actor state named like
 * the constant) it is left as written, as it always was. The rule reads
 * the tree codegen emits, so it covers every reference, whether or not
 * the typechecker walked it. The source name is kept for what speaks the
 * source language: the symbol catalog and export lists
 * (const_public_name). */
static void rename_entry_constants(ASTNode* program) {
    EntryConsts ec = { NULL, NULL, 0, { 0 } };
    for (int i = 0; i < program->child_count; i++) {
        if (entry_const_decl(program->children[i])) ec.count++;
    }
    if (ec.count == 0) return;
    ec.names = malloc(sizeof(char*) * (size_t)ec.count);
    ec.callable = calloc((size_t)ec.count, 1);
    if (!ec.names || !ec.callable) { free(ec.names); free(ec.callable); return; }
    strmap_init(&ec.index);
    ec.count = 0;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* cd = entry_const_decl(program->children[i]);
        if (!cd) continue;
        if (!cd->source_name) cd->source_name = strdup(cd->value);
        if (!cd->source_name) continue;
        int first = entry_const_at(&ec, cd->source_name);
        if (first < 0) {
            first = ec.count;
            strmap_put(&ec.index, cd->source_name, (void*)(intptr_t)(first + 1));
        }
        if (is_fnptr_const_decl(cd)) ec.callable[first] = 1;
        ec.names[ec.count++] = cd->source_name;
    }
    /* References first, against the names as written; then the
     * declarations themselves. */
    int* bound = calloc((size_t)ec.count, sizeof(int));
    if (!bound) { free(ec.names); free(ec.callable); strmap_free(&ec.index); return; }
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        collect_bound_consts(child, entry_const_decl(child), &ec, bound, i + 1);
        rename_const_refs_in(child, &ec, bound, i + 1);
    }
    free(bound);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* cd = entry_const_decl(program->children[i]);
        if (cd) prefix_value(cd);
    }
    free(ec.names);
    free(ec.callable);
    strmap_free(&ec.index);
}

/* The name a constant was declared with: what the symbol catalog records and
 * an export list names (#2292). */
static const char* const_public_name(const ASTNode* cd) {
    return cd->source_name ? cd->source_name : cd->value;
}

static int stdlib_symbol_cmp(const void* key, const void* elem) {
    return strcmp((const char*)key, *(const char* const*)elem);
}

/* #1366: is `name` a bare C symbol the standard library exposes? libaether.a
   is on the link line whether or not the module that owns the symbol was
   imported, so a name that matches one collides even with no import to see.
   The table is generated from the std module.ae files at build time, because a
   hand-kept list is exactly what let `string_replace_all` reach a release. */
static int is_stdlib_c_symbol(const char* name) {
    if (!name) return 0;
    return bsearch(name, AETHER_STDLIB_SYMBOLS, AETHER_STDLIB_SYMBOL_COUNT,
                   sizeof(AETHER_STDLIB_SYMBOLS[0]), stdlib_symbol_cmp) != NULL;
}

/* #1366: does this TU declare an extern C function called `name`? Both the
   file's own externs and every imported module's externs land as declarations
   in the one emitted .c. */
static int tu_declares_extern(ASTNode* program, const char* name) {
    if (!program || !name) return 0;
    if (is_stdlib_c_symbol(name)) return 1;
    ProgramIndex* ix = program_index(program);
    return ix && strmap_has(&ix->externs, name);
}

/* #1598: a renamed function is referenced in two shapes, and both have to
   move together or the emitted C names a symbol that no longer exists.

     _h(...)              AST_FUNCTION_CALL   — the call
     takes_fp(_h)         AST_IDENTIFIER      — the function used as a VALUE

   Renaming only the first is what made `server_get(raw, "/health", _h_health, 0)`
   fail with "'_h_health' undeclared; did you mean 'ae_h_health'?" — the
   compiler's own suggestion naming the definition it had just moved.

   The identifier half needs scope care that the call half does not: a local
   may legally shadow a top-level function name, and it is emitted verbatim
   (`_thing = 42` stays `_thing` while the function becomes `ae_thing`). So a
   subtree that REBINDS the name is skipped entirely — renaming there would
   rewrite the variable and break a program that compiles today.

   Skipping the whole subtree rather than tracking a scope stack is the
   conservative direction: it can only leave a reference un-renamed (the
   status quo ante for that one function), never rename a binding that should
   have stayed put. A shadowed name is also the case where passing the
   function as a value is unreachable anyway — the name resolves to the
   variable. */
static int subtree_rebinds_name(ASTNode* node, const char* name) {
    if (!node || !name) return 0;
    if ((node->type == AST_VARIABLE_DECLARATION ||
         node->type == AST_PATTERN_VARIABLE) &&
        node->value && strcmp(node->value, name) == 0) {
        return 1;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (subtree_rebinds_name(node->children[i], name)) return 1;
    }
    return 0;
}

static void rename_refs_in(ASTNode* node, const char* from, const char* to) {
    if (!node) return;
    if (node->type == AST_IDENTIFIER && node->value &&
        strcmp(node->value, from) == 0) {
        free(node->value);
        node->value = prefixed_name("", to);
        return;
    }
    for (int i = 0; i < node->child_count; i++) {
        rename_refs_in(node->children[i], from, to);
    }
}

static void rename_calls_to(ASTNode* node, const char* from, const char* to) {
    if (!node) return;
    if (node->type == AST_FUNCTION_CALL && node->value &&
        strcmp(node->value, from) == 0) {
        free(node->value);
        node->value = prefixed_name("", to);
    }
    for (int i = 0; i < node->child_count; i++) {
        rename_calls_to(node->children[i], from, to);
    }
}

/* Rename every reference to a renamed top-level function of the program:
   calls anywhere in the program's own code, plus bare value references in
   function bodies that do not rebind the name. Walks the program's top-level
   children so each function body is a separate shadowing decision.

   Code merged in from a module is left alone: a module's body never resolves
   to the program's own functions (#3088), so a bare `free(ctx)` there is the
   module's own `extern free`. Renaming it too sent std.cryptography's frees,
   and any module's call to an extern the program happened to define a
   function of the same name for (`abs`, `close`, `read`), to the program's
   function, with no diagnostic. */
static void rename_all_refs_to(ASTNode* program, const char* from, const char* to) {
    if (!program) return;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* top = program->children[i];
        if (!top || top->is_imported || top->origin_module) continue;
        rename_calls_to(top, from, to);
        /* The definition's own name lives on the node's value, not in an
           AST_IDENTIFIER child, so bodies are all we need to walk. */
        if (subtree_rebinds_name(top, from)) continue;
        rename_refs_in(top, from, to);
    }
}

/* #1366: a top-level function whose name matches an extern the same TU
   declares would emit two conflicting declarations of one C identifier: the
   user's definition and the stdlib prototype an import dragged in. Making the
   definition `static` removes the cross-TU collision but not this one, so
   rename the user's function to the same `ae_` spelling safe_c_name already
   uses for libc collisions. Dotted stdlib calls (`string.replace_all`) carry a
   different AST value and are untouched; a bare call in the program's own
   code resolves to the user's function, which is what gets renamed with it. A
   module's bare call is to its own extern and keeps the name (see
   rename_all_refs_to). */
/* A leading underscore at file scope is RESERVED for the C implementation
   (C11 §7.1.3), and MSVCRT/UCRT use that namespace heavily: _write, _read,
   _open, _close, _access, _aligned_malloc and dozens more are real declared
   functions there. Emitting an Aether `_write(...)` verbatim therefore lands
   on top of a CRT prototype and fails to compile:

       error: conflicting types for '_write'; have 'void(const char*, const char*)'
       note: previous declaration ... int(int, const void*, unsigned int)

   Windows-only, because glibc declares none of these — so the identical
   program builds clean on Linux and dies on MinGW, with the error pointing at
   generated C rather than at the function name. Reported from the aeb line,
   where one shared `_write(path, content)` fixture broke 10 of 118 tests.

   Renaming is the fix rather than `static` alone: a file-scope static whose
   name matches a declared CRT prototype is STILL a conflicting-types error at
   compile time. Same `ae_` spelling and same call-rewrite as the #1366 extern
   collision below, so the two read as one mechanism.

   Deliberately narrow: only a LEADING underscore, only top-level user
   functions. The trailing-underscore file-local convention (#279) is
   untouched — `write_` is exactly what a caller should reach for instead, and
   it already gets internal linkage. */
static int name_is_c_reserved(const char* name) {
    return name && name[0] == '_';
}

static void rename_leading_underscore_functions(ASTNode* program) {
    if (!program) return;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* fn = program->children[i];
        if (!fn || (fn->type != AST_FUNCTION_DEFINITION &&
                    fn->type != AST_BUILDER_FUNCTION)) continue;
        /* @c_callback names must stay externally addressable verbatim, and an
           imported function was already renamed by its own module pass. */
        if (fn->is_imported || is_c_callback(fn) || !fn->value) continue;
        if (!name_is_c_reserved(fn->value)) continue;

        /* `ae` + the name keeps the underscore, so `_write` becomes
           `ae_write` — readable in a backtrace and out of the reserved
           namespace, since the leading character is no longer `_`. */
        char* renamed = prefixed_name("ae", fn->value);
        rename_all_refs_to(program, fn->value, renamed);
        free(fn->value);
        fn->value = renamed;
    }
}

static void note_written_c_names(ASTNode* program) {
    strmap_free(&g_written_c_names);
    for (int i = 0; program && i < program->child_count; i++) {
        ASTNode* fn = program->children[i];
        if (!fn || (fn->type != AST_FUNCTION_DEFINITION && fn->type != AST_BUILDER_FUNCTION)) continue;
        const char* written = ast_written_name(fn);
        if (!written || strcmp(written, fn->value) == 0) continue;
        /* Beside an extern of the name, as rename_extern_colliding_functions
         * spells one. */
        strmap_put(&g_written_c_names, fn->value,
                   (void*)(tu_declares_extern(program, written) ? cg_internf("ae_%s", written)
                                                               : cg_internf("%s", written)));
    }
}

static void rename_extern_colliding_functions(ASTNode* program) {
    if (!program) return;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* fn = program->children[i];
        if (!fn || (fn->type != AST_FUNCTION_DEFINITION &&
                    fn->type != AST_BUILDER_FUNCTION)) continue;
        if (fn->is_imported || is_c_callback(fn) || !fn->value) continue;
        if (!tu_declares_extern(program, fn->value)) continue;

        char* renamed = prefixed_name("ae_", fn->value);
        rename_all_refs_to(program, fn->value, renamed);
        /* A library publishes it as it was written (ast_written_name). */
        if (fn->source_name) free(fn->value);
        else fn->source_name = fn->value;
        fn->value = renamed;
    }
}

/* ---- link-requirement emission (emit-link-requirements-from-import-graph) --
 *
 * aetherc resolves the full import graph, so it knows exactly which native
 * libraries a program pulls in. We emit that as a `// aether-link:` comment on
 * the first line of the generated C, so a downstream build that links the .c
 * doesn't have to rediscover the list by `undefined reference` archaeology:
 *
 *     // aether-link: -lsqlite3 -lssl -lcrypto -lpcre2-8
 *     AE_LINK="$(sed -n 's|^// aether-link:||p' out.c)"; cc ... out.c $AE_LINK
 *
 * Only libraries INTRODUCED BY imports appear here; the runtime baseline
 * (-laether -pthread -lm, winsock/bcrypt on Windows) stays with
 * `ae cflags --libs`, as the ask specifies. The mapping is a static table
 * keyed on the dotted module name — the same shape as the `gated[]`
 * capability table in aetherc.c — using the canonical pkg-config `-l` names,
 * which are stable across Linux/macOS/MinGW (only -L paths differ, and those
 * belong to the consumer). It is matched against the RESOLVED import closure
 * (global_module_registry, which module_orchestrate populates transitively),
 * so an import reached only through another module still contributes its libs.
 * Order is table order (stable); tokens are de-duplicated. */
typedef struct { const char* module; const char* libs; } AetherLinkReq;

/* Truthful, per-module: each entry names a module whose C backing directly
 * links the given lib (verified against the extern references in the std C
 * sources -- openssl in std/net + std/http/client + std/cryptography, pcre2 in
 * std/regex, nghttp2 in std/net + h2, zlib in std/zlib + http/middleware).
 * Matched by EXACT dotted name, deliberately: the pure-Aether crypto submodules
 * (std.cryptography.sha, .blake2, etc.) carry no native dep and must NOT
 * inherit std.cryptography's openssl. New native-backed modules add a row. */
static const AetherLinkReq g_link_reqs[] = {
    { "std.regex",            "-lpcre2-8" },
    { "std.net",              "-lssl -lcrypto -lnghttp2" },
    { "std.http",             "-lssl -lcrypto -lnghttp2" },
    { "std.http.client",      "-lssl -lcrypto" },
    { "std.http.server.h2",   "-lnghttp2 -lssl -lcrypto" },
    { "std.cryptography",     "-lssl -lcrypto" },
    /* Base64 entry points share aether_cryptography.o with OpenSSL users. */
    { "std.encoding",         "-lssl -lcrypto" },
    { "std.zlib",             "-lz" },
    { "std.brotli",           "-lbrotlienc -lbrotlidec -lbrotlicommon" },
    { "std.zstd",             "-lzstd" },
    { "std.yaml",             "-lfyaml" },
    /* These veneers reference the HTTP server/client objects from C, not
     * through Aether imports. Account for those archive dependencies too. */
    { "std.http.middleware",  "-lz -lssl -lcrypto -lnghttp2" },
    { "std.http.proxy",       "-lssl -lcrypto -lnghttp2" },
    { "std.http.script_gateway", "-lssl -lcrypto -lnghttp2" },
    { "std.audio",            "-lpthread -ldl -lm" },
    /* contrib.sqlite's row moved into contrib/sqlite/module.ae as
     * `@link(...)` (#1259): the module owns its native deps, the compiler
     * owns only the union-over-closure mechanism. */
};
static const int g_link_req_count = (int)(sizeof(g_link_reqs) / sizeof(g_link_reqs[0]));

/* True if `mod` (a dotted module name) is in the program's resolved import
 * closure. Prefers the transitive registry; falls back to direct imports on
 * the program AST if the registry is unavailable (e.g. a bare codegen call). */
static int program_imports_module(ASTNode* program, const char* mod) {
    if (global_module_registry) {
        for (int i = 0; i < global_module_registry->module_count; i++) {
            AetherModule* m = global_module_registry->modules[i];
            if (m && m->name && strcmp(m->name, mod) == 0) return 1;
        }
    }
    if (program) {
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* c = program->children[i];
            if (c && c->type == AST_IMPORT_STATEMENT && c->value &&
                strcmp(c->value, mod) == 0) return 1;
        }
    }
    return 0;
}

/* The link tokens, @source paths, and @c_include headers and directories of
 * an import closure: heap strings, deduplicated, in first-seen order, grown
 * as needed. Fixed tables (64 tokens, 256 sources, 64 headers and 64
 * directories of under 400 bytes) dropped or cut what did not fit, and a
 * missing -l, C file or -I surfaces as a link or compile error far from its
 * cause (#2537). Out of memory ends the compile, as aether_xrealloc does. */
typedef struct { char** items; int count; int cap; } CgStrSet;

/* Adds the `len` bytes at `s` unless already present. 1 when added. */
static int cg_strset_add(CgStrSet* set, const char* s, size_t len) {
    for (int i = 0; i < set->count; i++) {
        if (strlen(set->items[i]) == len && memcmp(set->items[i], s, len) == 0) return 0;
    }
    if (set->count == set->cap) {
        set->cap = set->cap ? set->cap * 2 : 16;
        set->items = (char**)aether_xrealloc(set->items, (size_t)set->cap * sizeof(char*));
    }
    char* copy = (char*)aether_xrealloc(NULL, len + 1);
    memcpy(copy, s, len);
    copy[len] = '\0';
    set->items[set->count++] = copy;
    return 1;
}

static void cg_strset_free(CgStrSet* set) {
    for (int i = 0; i < set->count; i++) free(set->items[i]);
    free(set->items);
    set->items = NULL;
    set->count = set->cap = 0;
}

/* Emit `// aether-link: <tokens>` as the first line of the TU when the import
 * closure introduces any native-library dependency. De-dupes tokens across
 * modules (e.g. std.http and std.cryptography both want -lssl -lcrypto). */
/* Split `flags` on spaces and add each token to `toks` unless already
 * present. */
/* A flag whose argument is the next word is kept with it, as one unit:
 * deduplicated word by word, `-framework AppKit -framework Foundation` lost
 * its second `-framework`, and the linker took `Foundation` for a file. */
static int flag_takes_next_word(const char* tok, size_t len) {
    static const char* const flags[] = {
        "-framework", "-weak_framework", "-Xlinker", "-Xclang", "-Xpreprocessor",
        "-include", "-imacros", "-isystem", "-idirafter", "-iquote", "-isysroot",
        "-arch", "-target", "-x", "-I", "-L", "-D", "-U", "-l", "-u", NULL
    };
    for (int i = 0; flags[i]; i++)
        if (strlen(flags[i]) == len && memcmp(flags[i], tok, len) == 0) return 1;
    return 0;
}

static void add_link_tokens(const char* flags, CgStrSet* toks) {
    const char* s = flags;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        const char* start = s;
        while (*s && *s != ' ') s++;
        if (flag_takes_next_word(start, (size_t)(s - start))) {
            const char* arg = s;
            while (*arg == ' ') arg++;
            if (*arg) {
                s = arg;
                while (*s && *s != ' ') s++;
            }
        }
        cg_strset_add(toks, start, (size_t)(s - start));
    }
}

static void emit_link_requirements(CodeGenerator* gen, ASTNode* program) {
    /* Accumulate unique tokens in first-seen (table) order. */
    CgStrSet toks = { 0 };
    for (int r = 0; r < g_link_req_count; r++) {
        if (!program_imports_module(program, g_link_reqs[r].module)) continue;
        add_link_tokens(g_link_reqs[r].libs, &toks);
    }

    /* #1259: module-declared deps. A module's own `@link("...")` directives
     * travel in its AST; union them across the resolved import closure (and
     * the entry program itself), so no module needs a row in the static
     * table above. Same dedup, same first-seen ordering. */
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (c && c->type == AST_LINK_DIRECTIVE && c->value)
            add_link_tokens(c->value, &toks);
    }
    if (global_module_registry) {
        for (int m = 0; m < global_module_registry->module_count; m++) {
            AetherModule* mod = global_module_registry->modules[m];
            if (!mod || !mod->ast) continue;
            for (int i = 0; i < mod->ast->child_count; i++) {
                ASTNode* c = mod->ast->children[i];
                if (c && c->type == AST_LINK_DIRECTIVE && c->value)
                    add_link_tokens(c->value, &toks);
            }
        }
    }
    if (toks.count == 0) return;

    fputs("// aether-link:", gen->output);
    for (int i = 0; i < toks.count; i++)
        fprintf(gen->output, " %s", toks.items[i]);
    fputc('\n', gen->output);
    cg_strset_free(&toks);
}

static void add_source_directive(ASTNode* c, CgStrSet* paths) {
    if (!c || c->type != AST_SOURCE_DIRECTIVE || !c->value) return;
    /* Existence was checked, and the file recorded as a dependency, when the
     * module was orchestrated (module_check_source_directives). */
    char* path = module_resolve_source_directive(c);
    if (!path) {
        fprintf(stderr, "aetherc: out of memory listing the @source files\n");
        exit(1);
    }
    cg_strset_add(paths, path, strlen(path));
    free(path);
}

/* #1986: the headers modules ask for, deduplicated, in first-seen order.
 * Emitted with the other includes, before anything this file declares, so a
 * `static inline` the header carries is the definition the calls see. Like
 * `@link` and `@source` it is AST-derived: an import dropped by a losing
 * `when defined(...)` region takes its include with it. */
/* The directory a node's file sits in, "." when the path has none (an entry
 * file named without one). "." rather than nothing: the generated C lives in
 * a build directory, so the module's own directory has to reach the include
 * path either way. Returned as the first `*len` bytes of the result, which
 * is `file` itself or ".", so no length is cut. */
static const char* c_include_dir_of(const char* file, size_t* len) {
    const char* cut = NULL;
    for (const char* q = file ? file : ""; *q; q++)
        if (*q == '/' || *q == '\\') cut = q;
    if (!cut) { *len = 1; return "."; }
    *len = (size_t)(cut - file);
    return file;
}

/* #2676: the system header of every libc function a program (or a module in
 * its closure) declares with `extern` and codegen does not declare itself
 * (libc_extern_header), once each. Guarded with __has_include, so a header a
 * platform lacks (<sys/wait.h> on Windows) is simply absent and its
 * functions undeclared there, as they would be in C. */
static void emit_libc_extern_headers(CodeGenerator* gen, ASTNode* program) {
    CgStrSet seen = { 0 };
    int mods = global_module_registry ? global_module_registry->module_count : 0;
    for (int m = -1; m < mods; m++) {
        ASTNode* ast = m < 0 ? program
                             : (global_module_registry->modules[m]
                                    ? global_module_registry->modules[m]->ast : NULL);
        if (!ast) continue;
        for (int i = 0; i < ast->child_count; i++) {
            ASTNode* c = ast->children[i];
            if (!c || c->type != AST_EXTERN_FUNCTION || !c->value) continue;
            const char* sym = extern_c_symbol(c);
            const char* h = libc_extern_header(sym ? sym : c->value);
            if (!h) continue;
            /* #2799: cl.exe's library declares the POSIX names of
             * <unistd.h> (which it does not have) in <io.h> and
             * <process.h>. */
            const char* mh = libc_extern_msvc_header(sym ? sym : c->value);
            char key[96];
            snprintf(key, sizeof(key), "%s|%s", h, mh ? mh : "");
            if (!cg_strset_add(&seen, key, strlen(key))) continue;
            if (mh) fprintf(gen->output, "#if defined(_MSC_VER)\n#  include <%s>\n#elif", mh);
            else fprintf(gen->output, "#if");
            fprintf(gen->output,
                    " defined(__has_include)\n"
                    "#  if __has_include(<%s>)\n"
                    "#    include <%s>\n"
                    "#  endif\n"
                    "#else\n"
                    "#  include <%s>\n"
                    "#endif\n", h, h, h);
        }
    }
    cg_strset_free(&seen);
}

static void emit_c_include_directives(CodeGenerator* gen, ASTNode* program) {
    /* Deduplicated by header name AND the directory it came from: two
     * modules may each ship an `api.h`, and a single `#include "api.h"`
     * would reach whichever -I came first. */
    CgStrSet seen = { 0 };
    ASTNode* sources[2] = { program, NULL };
    for (int pass = 0; pass < 2; pass++) {
        int mods = (pass == 1 && global_module_registry) ? global_module_registry->module_count : 0;
        for (int m = -1; m < mods; m++) {
            ASTNode* ast = NULL;
            if (pass == 0) { if (m >= 0) break; ast = sources[0]; }
            else { if (m < 0) continue;
                   AetherModule* mod = global_module_registry->modules[m];
                   ast = mod ? mod->ast : NULL; }
            if (!ast) continue;
            for (int i = 0; i < ast->child_count; i++) {
                ASTNode* c = ast->children[i];
                if (!c || c->type != AST_C_INCLUDE_DIRECTIVE || !c->value) continue;
                size_t dlen;
                const char* dir = c_include_dir_of(c->source_file, &dlen);
                size_t vlen = strlen(c->value);
                char* key = (char*)aether_xrealloc(NULL, dlen + 1 + vlen + 1);
                memcpy(key, dir, dlen);
                key[dlen] = '|';
                memcpy(key + dlen + 1, c->value, vlen + 1);
                if (cg_strset_add(&seen, key, dlen + 1 + vlen))
                    fprintf(gen->output, "#include \"%s\"\n", c->value);
                free(key);
            }
        }
    }
    cg_strset_free(&seen);
}

/* #1986: the directories the `@c_include` headers live in, as
 * `// aether-include: <dir>` lines beside the link and source ones. The
 * generated C says `#include "api.h"` — the name as written, so the file
 * stays portable and a `--emit=csrc` consumer sees no machine paths — and
 * `ae` turns these lines into the `-I` flags that make that name resolve.
 * The stdlib's own directories are on the path already; a module anywhere
 * else would otherwise have its header found only by luck. */
static void emit_c_include_dirs(CodeGenerator* gen, ASTNode* program) {
    CgStrSet dirs = { 0 };
    for (int pass = 0; pass < 2; pass++) {
        int mods = (pass == 1 && global_module_registry) ? global_module_registry->module_count : 0;
        for (int m = -1; m < mods; m++) {
            ASTNode* ast = NULL;
            if (pass == 0) { if (m >= 0) break; ast = program; }
            else { if (m < 0) continue;
                   AetherModule* mod = global_module_registry->modules[m];
                   ast = mod ? mod->ast : NULL; }
            if (!ast) continue;
            for (int i = 0; i < ast->child_count; i++) {
                ASTNode* c = ast->children[i];
                if (!c || c->type != AST_C_INCLUDE_DIRECTIVE) continue;
                size_t dlen;
                const char* dir = c_include_dir_of(c->source_file, &dlen);
                cg_strset_add(&dirs, dir, dlen);
            }
        }
    }
    for (int i = 0; i < dirs.count; i++)
        fprintf(gen->output, "// aether-include: %s\n", codegen_output_path(dirs.items[i]));   /* #3890 */
    cg_strset_free(&dirs);
}

/* #2125: module-owned C sources. Every `@source` in the entry program and in
 * every module of the resolved import closure, deduplicated by resolved path,
 * one per line so a path with spaces survives: the build compiles each into
 * the program. A losing `when defined(...)` import is gone before codegen, so
 * its sources are dropped with its `@link` flags. */
static void emit_source_requirements(CodeGenerator* gen, ASTNode* program) {
    CgStrSet paths = { 0 };
    for (int i = 0; i < program->child_count; i++)
        add_source_directive(program->children[i], &paths);
    if (global_module_registry) {
        for (int m = 0; m < global_module_registry->module_count; m++) {
            AetherModule* mod = global_module_registry->modules[m];
            if (!mod || !mod->ast) continue;
            for (int i = 0; i < mod->ast->child_count; i++)
                add_source_directive(mod->ast->children[i], &paths);
        }
    }
    for (int i = 0; i < paths.count; i++)
        fprintf(gen->output, "// aether-source: %s\n", codegen_output_path(paths.items[i]));   /* #3890 */
    cg_strset_free(&paths);
}

/* A module's build flags, beside its link and source lines: `@cflags`
 * tokens and `@pkg_config` packages, from the entry program and every module
 * of the import closure, so a `when target.os` arm that lost takes its flags
 * with it. ae (tools/ae.c, get_aether_include_flags and the link readers)
 * and aeb read these lines:
 *   // aether-cflags: <tokens>             every @cflags token, once each,
 *                                          and -D<NAME> for a required
 *                                          @pkg_config's define:
 *   // aether-pkg-config: <packages>       required packages, once each
 *   // aether-pkg-config-optional: <packages> [-D<NAME>]
 *                                          one line per optional directive:
 *                                          its packages' flags, and the
 *                                          define, only when all are found */
static void emit_module_build_flags(CodeGenerator* gen, ASTNode* program) {
    CgStrSet cflags = { 0 };
    CgStrSet pkgs = { 0 };
    CgStrSet optional = { 0 };
    int mods = global_module_registry ? global_module_registry->module_count : 0;
    for (int m = -1; m < mods; m++) {
        ASTNode* ast = m < 0 ? program
                             : (global_module_registry->modules[m]
                                    ? global_module_registry->modules[m]->ast : NULL);
        if (!ast) continue;
        for (int i = 0; i < ast->child_count; i++) {
            ASTNode* c = ast->children[i];
            if (!c || !c->value) continue;
            if (c->type == AST_CFLAGS_DIRECTIVE) {
                add_link_tokens(c->value, &cflags);
                continue;
            }
            if (c->type != AST_PKG_CONFIG_DIRECTIVE) continue;
            const char* ann = c->annotation ? c->annotation : "";
            const char* def = strstr(ann, "define=");
            if (strncmp(ann, "optional", 8) == 0) {
                const char* line = def ? aether_internf("%s -D%s", c->value, def + 7)
                                 : aether_internf("%s", c->value);
                cg_strset_add(&optional, line, strlen(line));
                continue;
            }
            add_link_tokens(c->value, &pkgs);
            if (def) {
                const char* d = aether_internf("-D%s", def + 7);
                cg_strset_add(&cflags, d, strlen(d));
            }
        }
    }
    if (cflags.count) {
        fputs("// aether-cflags:", gen->output);
        for (int i = 0; i < cflags.count; i++) fprintf(gen->output, " %s", cflags.items[i]);
        fputc('\n', gen->output);
    }
    if (pkgs.count) {
        fputs("// aether-pkg-config:", gen->output);
        for (int i = 0; i < pkgs.count; i++) fprintf(gen->output, " %s", pkgs.items[i]);
        fputc('\n', gen->output);
    }
    for (int i = 0; i < optional.count; i++)
        fprintf(gen->output, "// aether-pkg-config-optional: %s\n", optional.items[i]);
    cg_strset_free(&cflags);
    cg_strset_free(&pkgs);
    cg_strset_free(&optional);
}

/* A module's build flags are its own sources' as well as the program's: one
 * line per @source file of a module (or the entry program) that declares
 * @cflags or @pkg_config, so ae compiles that file with its own module's
 * flags and no other module's (aether-ui's -fobjc-arc does not reach
 * another module's manual retain/release .m). Tab-separated, the path first
 * (it may hold spaces):
 *   // aether-source-flags: <path>\t<@cflags tokens>\t<required packages>\t<optional>
 * where <optional> is each optional directive's "<packages> [-D<NAME>]",
 * joined with ';'. A module with sources and no flags writes nothing: its
 * files compile with none. The generated C still takes every module's flags
 * (emit_module_build_flags), since it compiles their @c_include headers. */
static void emit_source_flags(CodeGenerator* gen, ASTNode* program) {
    int mods = global_module_registry ? global_module_registry->module_count : 0;
    CgStrSet done = { 0 };
    for (int m = -1; m < mods; m++) {
        ASTNode* ast = m < 0 ? program
                             : (global_module_registry->modules[m]
                                    ? global_module_registry->modules[m]->ast : NULL);
        if (!ast) continue;
        CgStrSet cflags = { 0 };
        CgStrSet pkgs = { 0 };
        CgStrSet optional = { 0 };
        CgStrSet paths = { 0 };
        for (int i = 0; i < ast->child_count; i++) {
            ASTNode* c = ast->children[i];
            if (!c) continue;
            if (c->type == AST_SOURCE_DIRECTIVE) { add_source_directive(c, &paths); continue; }
            if (!c->value) continue;
            if (c->type == AST_CFLAGS_DIRECTIVE) { add_link_tokens(c->value, &cflags); continue; }
            if (c->type != AST_PKG_CONFIG_DIRECTIVE) continue;
            const char* ann = c->annotation ? c->annotation : "";
            const char* def = strstr(ann, "define=");
            if (strncmp(ann, "optional", 8) == 0) {
                const char* line = def ? aether_internf("%s -D%s", c->value, def + 7)
                                 : aether_internf("%s", c->value);
                cg_strset_add(&optional, line, strlen(line));
                continue;
            }
            add_link_tokens(c->value, &pkgs);
            if (def) {
                const char* d = aether_internf("-D%s", def + 7);
                cg_strset_add(&cflags, d, strlen(d));
            }
        }
        if (paths.count && (cflags.count || pkgs.count || optional.count)) {
            for (int k = 0; k < paths.count; k++) {
                const char* path = codegen_output_path(paths.items[k]);
                size_t plen = strlen(path);
                /* One module's line per file: a file two modules name takes
                 * the first one's flags. */
                if (!cg_strset_add(&done, path, plen)) continue;
                fprintf(gen->output, "// aether-source-flags: %s\t", path);
                for (int i = 0; i < cflags.count; i++) fprintf(gen->output, "%s%s", i ? " " : "", cflags.items[i]);
                fputc('\t', gen->output);
                for (int i = 0; i < pkgs.count; i++) fprintf(gen->output, "%s%s", i ? " " : "", pkgs.items[i]);
                fputc('\t', gen->output);
                for (int i = 0; i < optional.count; i++) fprintf(gen->output, "%s%s", i ? ";" : "", optional.items[i]);
                fputc('\n', gen->output);
            }
        }
        cg_strset_free(&cflags);
        cg_strset_free(&pkgs);
        cg_strset_free(&optional);
        cg_strset_free(&paths);
    }
    cg_strset_free(&done);
}

/* `// aether-entry: main` when the program defines main(), nothing otherwise.
 *
 * Reported the way link, source and include requirements are: as a fact the
 * driver reads from the generated file's header. `ae` needs it before it
 * links an executable, because a program with no main() compiles cleanly and
 * then dies in the LINKER, as `undefined reference to WinMain` from MinGW,
 * `undefined symbol: main` from ld.lld -- a message about the C runtime that
 * names nothing the user wrote. `--emit=both` under `--target` used to be
 * rejected outright partly to avoid exactly that, which only hid it for one
 * mode on one path. With this, every executable build can say what is wrong.
 *
 * Decided here rather than refused by the compiler, because the compiler is
 * right to compile such a file: a library, an object, emitted C, a
 * documentation block whose main lives in a host, and every test that runs
 * `aetherc x.ae out.c` to inspect codegen all legitimately have none. Only
 * the executable LINK needs one. */
static void emit_entry_point(CodeGenerator* gen, ASTNode* program) {
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* c = program->children[i];
        if (!c) continue;
        if (c->type == AST_MAIN_FUNCTION ||
            (c->type == AST_FUNCTION_DEFINITION && c->value &&
             strcmp(c->value, "main") == 0)) {
            fputs("// aether-entry: main\n", gen->output);
            return;
        }
    }
}

/* ---- trusted names in sandbox.enforce (see analysis/sandbox_trust.h) ----
 *
 * A call to a trusted function inside an enforced block is routed through a
 * wrapper with the target's exact signature. The caller evaluates the
 * arguments as usual, still inside the sandbox; the wrapper drops the sandbox
 * depth to the level its enforce site was entered at, calls the target, and
 * puts the depth back. Wrapping the call expression inline instead would
 * evaluate the arguments after the drop, so `foo(fs.read(secret))` would read
 * the secret unsandboxed. A panic that unwinds out of the target skips the
 * restore; the catching `try` restores the depth instead (gen->uses_sandbox). */

/* The function a trusted call resolves to, or NULL (an extern, a closure). */
ASTNode* sandbox_trust_target(CodeGenerator* gen, const ASTNode* call) {
    if (!gen || !gen->program || !call || !call->value) return NULL;
    ASTNode* def = find_function_definition_by_name(gen->program, call->value);
    if (def) return def;
    return find_function_definition_by_name(gen->program,
                                            codegen_normalise_callee(call->value));
}

/* The C name of the wrapper for `def` at enforce site `site`. */
const char* sandbox_trust_wrapper_name(ASTNode* def, int site) {
    const char* cb = c_callback_symbol(def);
    return cg_internf("_aether_sbx%d_%s", site, cb ? cb : safe_c_name(def->value));
}

/* The return type exactly as the forward declaration spells it. */
static int emit_trust_return_type(CodeGenerator* gen, ASTNode* def) {
    Type* ret_type = def->node_type;
    int has_ret = has_return_value(def);
    int unannotated = (!ret_type || ret_type->kind == TYPE_VOID || ret_type->kind == TYPE_UNKNOWN);
    if (unannotated && has_ret) {
        fprintf(gen->output, "int");
        return 1;
    }
    if (unannotated) {
        fprintf(gen->output, "void");
        return 0;
    }
    fprintf(gen->output, "%s", c_result_type(ret_type));
    return 1;
}

static void emit_sandbox_trust_wrappers(CodeGenerator* gen, ASTNode* program) {
    (void)program;
    int n = sandbox_trust_call_count();
    if (n == 0 || !gen->uses_sandbox) return;
    ASTNode** seen_def = calloc((size_t)n, sizeof(ASTNode*));
    int* seen_site = calloc((size_t)n, sizeof(int));
    int seen = 0;
    print_line(gen, "// sandbox.enforce trusted-call wrappers");
    for (int i = 0; i < n; i++) {
        const ASTNode* call = sandbox_trust_call_at(i);
        int site = sandbox_trust_site_of_call(call);
        if (site == 0) continue;
        ASTNode* def = sandbox_trust_target(gen, call);
        if (!def) {
            fprintf(gen->output,
                    "#error \"sandbox.enforce: '%s' is trusted, but only an Aether function can be "
                    "(this one is an extern or not a function)\"\n",
                    call->value ? call->value : "?");
            continue;
        }
        int dup = 0;
        for (int k = 0; k < seen; k++) {
            if (seen_def[k] == def && seen_site[k] == site) { dup = 1; break; }
        }
        if (dup) continue;
        seen_def[seen] = def;
        seen_site[seen] = site;
        seen++;
        if (def->type == AST_BUILDER_FUNCTION ||
            annotation_has_marker(def->annotation, "varargs")) {
            fprintf(gen->output,
                    "#error \"sandbox.enforce: '%s' cannot be trusted: builder and C-variadic "
                    "functions are not supported; trust a plain function that calls it\"\n",
                    def->value);
            continue;
        }
        int unsupported = 0;
        for (int j = 0; j < def->child_count; j++) {
            ASTNode* p = def->children[j];
            if (p && (p->type == AST_PATTERN_LIST || p->type == AST_PATTERN_CONS ||
                      p->type == AST_PATTERN_LITERAL || p->type == AST_PATTERN_STRUCT)) {
                unsupported = 1;
            }
        }
        if (unsupported) {
            fprintf(gen->output,
                    "#error \"sandbox.enforce: '%s' cannot be trusted: it matches on its "
                    "parameters; trust a plain function that calls it\"\n",
                    def->value);
            continue;
        }
        const char* wname = sandbox_trust_wrapper_name(def, site);
        const char* cb = c_callback_symbol(def);
        const char* target = cb ? cb : safe_c_name(def->value);

        fprintf(gen->output, "static AETHER_MAYBE_UNUSED ");
        int returns = emit_trust_return_type(gen, def);
        fprintf(gen->output, " %s(", wname);
        int pc = 0;
        for (int j = 0; j < def->child_count; j++) {
            ASTNode* p = def->children[j];
            if (!p || p->type == AST_GUARD_CLAUSE || p->type == AST_BLOCK) continue;
            if (p->type != AST_PATTERN_VARIABLE && p->type != AST_VARIABLE_DECLARATION) continue;
            if (pc > 0) fprintf(gen->output, ", ");
            char pname[32];
            snprintf(pname, sizeof pname, "_aether_sbx_p%d", pc);
            if (is_fnptr_type(p->node_type)) {
                emit_fnptr_decl(gen, p->node_type, pname);
            } else {
                generate_type(gen, p->node_type);
                fprintf(gen->output, " %s", pname);
            }
            pc++;
        }
        if (pc == 0) fprintf(gen->output, "void");
        fprintf(gen->output, ") {\n");
        fprintf(gen->output, "    int _aether_sbx_saved = aether_sandbox_trust_enter(&_aether_sandbox_image, %d);\n", site);
        fprintf(gen->output, "    ");
        if (returns) {
            emit_trust_return_type(gen, def);
            fprintf(gen->output, " _aether_sbx_r = ");
        }
        fprintf(gen->output, "%s(", target);
        for (int k = 0; k < pc; k++) {
            fprintf(gen->output, "%s_aether_sbx_p%d", k ? ", " : "", k);
        }
        fprintf(gen->output, ");\n");
        fprintf(gen->output, "    aether_sandbox_restore(_aether_sbx_saved);\n");
        if (returns) fprintf(gen->output, "    return _aether_sbx_r;\n");
        fprintf(gen->output, "}\n");
    }
    free(seen_def);
    free(seen_site);
}


static void emit_static_struct_init_at(CodeGenerator* gen, ASTNode* lit, int depth);
static void emit_static_value_init_at(CodeGenerator* gen, ASTNode* v, int depth);

/* #2590: a module-level `var` of a struct type set to a struct literal of
 * constants, as an initializer list: `{ .a = 0, .b = 0 }`, which C takes for
 * a file-scope static where the compound literal `(T){ ... }` is not a
 * constant. A field holding another such literal nests the same way; fields
 * left out, string trackers among them, start at zero. */
static void emit_static_struct_init(CodeGenerator* gen, ASTNode* lit) {
    emit_static_struct_init_at(gen, lit, 0);
}

/* The program's file-scope `const` named `name` whose value is a struct
 * literal of constants (`const ORIGIN = XY { x: 0, y: 0 }`), or NULL. */
static ASTNode* file_scope_struct_const(ASTNode* program, const char* name) {
    for (int i = 0; program && name && i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (cd && cd->type == AST_EXPORT_STATEMENT && cd->child_count > 0) cd = cd->children[0];
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value || cd->child_count == 0 ||
            strcmp(cd->value, name) != 0) continue;
        if (cd->annotation) return NULL;
        return cd->children[0] && cd->children[0]->type == AST_STRUCT_LITERAL ? cd : NULL;
    }
    return NULL;
}

/* A value in a static's initializer: a struct literal of constants as its
 * initializer list, and a struct `const` it names as that constant's own
 * list, since the `static const` object is not a constant expression to C
 * (#2799). Anything else as its expression. */
static void emit_static_value_init_at(CodeGenerator* gen, ASTNode* v, int depth) {
    if (v && v->type == AST_STRUCT_LITERAL) {
        emit_static_struct_init_at(gen, v, depth);
        return;
    }
    ASTNode* named = (v && v->type == AST_IDENTIFIER && depth < 64)
                         ? file_scope_struct_const(gen->program, v->value) : NULL;
    if (named) {
        emit_static_struct_init_at(gen, named->children[0], depth + 1);
        return;
    }
    generate_expression(gen, v);
}

void emit_static_value_init(CodeGenerator* gen, ASTNode* v) {
    emit_static_value_init_at(gen, v, 0);
}

/* A `const` array whose elements are structs, `[XY { x: 1, y: 2 }, ...]`:
 * each element as its initializer list. The compound literal a struct
 * literal is elsewhere (`(XY){ ... }`) is not a constant to ISO C, so a
 * static array of them was refused. Other arrays keep their expression. */
void emit_static_array_init(CodeGenerator* gen, ASTNode* arr, Type* elem_type) {
    if (!arr || arr->type != AST_ARRAY_LITERAL || !elem_type ||
        elem_type->kind != TYPE_STRUCT) {
        generate_expression(gen, arr);
        return;
    }
    int saved = gen->in_const_init;
    if (!saved) gen->in_const_init = 1;
    fprintf(gen->output, "{ ");
    for (int i = 0; i < arr->child_count; i++) {
        if (i > 0) fprintf(gen->output, ", ");
        emit_static_value_init(gen, arr->children[i]);
    }
    if (arr->child_count == 0) fprintf(gen->output, "0");
    fprintf(gen->output, " }");
    gen->in_const_init = saved;
}

static void emit_static_struct_init_at(CodeGenerator* gen, ASTNode* lit, int depth) {
    /* A header-defined struct's string field is C's `const char*`: a plain
     * C literal, not the AetherString an Aether field holds. */
    int c_imported = lit->value && aether_is_c_import_struct(lit->value);
    ASTNode* sdef = (gen->program && lit->value)
                    ? find_struct_definition_by_name(gen->program, lit->value) : NULL;
    fprintf(gen->output, "{ ");
    int emitted = 0;
    for (int i = 0; i < lit->child_count; i++) {
        ASTNode* fi = lit->children[i];
        if (!fi || fi->type != AST_ASSIGNMENT || !fi->value || fi->child_count < 1) continue;
        ASTNode* v = fi->children[0];
        Type* ft = NULL;
        for (int k = 0; sdef && k < sdef->child_count; k++) {
            ASTNode* f = sdef->children[k];
            if (f && f->type == AST_STRUCT_FIELD && f->value && strcmp(f->value, fi->value) == 0) {
                ft = f->node_type;
                break;
            }
        }
        if (emitted++ > 0) fprintf(gen->output, ", ");
        fprintf(gen->output, ".%s = ", fi->value);
        if (v->type == AST_STRUCT_LITERAL ||
            (v->type == AST_IDENTIFIER && file_scope_struct_const(gen->program, v->value))) {
            emit_static_value_init_at(gen, v, depth + 1);
        } else if (c_imported && v->type == AST_LITERAL && v->value &&
                   v->node_type && v->node_type->kind == TYPE_STRING) {
            emit_c_string_literal(gen, v->value);
        } else if (v->type == AST_NULL_LITERAL && ft && ft->kind == TYPE_FUNCTION &&
                   !ft->is_fnptr) {
            /* A closure field: the zero closure, as `var f: fn = null` is
             * (#2525); `NULL` is not an initializer for the struct. */
            fprintf(gen->output, "{0}");
        } else if (is_empty_slice_value(v) ||
                   (type_is_slice(ft) && (v->type == AST_NULL_LITERAL ||
                                          (v->type == AST_ARRAY_LITERAL && v->child_count == 0)))) {
            /* #2792: a `T[]` field's empty slice (`[]` or `null`), the
             * constant a `T[]` global takes too (#2785). */
            fprintf(gen->output, "{0}");
        } else {
            generate_expression(gen, v);
        }
    }
    if (emitted == 0) fprintf(gen->output, "0");
    fprintf(gen->output, " }");
}

/* #701: each mutable module-level `var` as a file-scope static (the name was
 * registered with the constants). Emitted after the function prototypes and
 * the adapter declarations, because an initializer may name a function: a
 * `fn(ptr, int)` global holds the function's address, through its #2586
 * adapter when it returns a string (#2623). Before them, the name was
 * undeclared where the static was defined. Still before every function body
 * and closure, which read and write these statics. A function-valued `const`
 * is emitted here too, for the same reason (#2648). */
/* #2799: the program's file-scope constant `name` whose C is `static const T
 * name = (value)`: a scalar or a string, not an array, an optional, a module
 * `var`, a function or a header's constant. NULL for anything else. */
ASTNode* file_scope_value_const(ASTNode* program, const char* name) {
    for (int i = 0; program && name && i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (cd && cd->type == AST_EXPORT_STATEMENT && cd->child_count > 0) cd = cd->children[0];
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value || cd->child_count == 0 ||
            strcmp(cd->value, name) != 0) continue;
        /* One rule with the sweep that leaves such a constant without a
         * static when only initializers name it (#3892). */
        return ast_const_written_as_value(cd) ? cd : NULL;
    }
    return NULL;
}

/* #2799: a function named as a closure value, as a static's initializer: the
 * closure's fields as an initializer list. Its expression form is a compound
 * literal, `(_AeClosure){ ... }`, which ISO C does not count as a constant
 * (cl.exe, C2099; GCC takes it). Returns 0 for any other value. */
static int emit_static_fn_value_init(CodeGenerator* gen, ASTNode* v) {
    if (!v || v->type != AST_IDENTIFIER || !v->value || !v->annotation ||
        strcmp(v->annotation, "fn_value") != 0 ||
        !find_function_definition_by_name(gen->program, v->value)) return 0;
    register_bare_fn_adapter(gen, v->value);
    fprintf(gen->output, "{ .fn = (void(*)(void))_aether_bare_adapter_%s, .env = NULL }",
            v->value);
    return 1;
}

/* #3049: the file-scope `const` named `name` whose value is an optional, or
 * NULL. */
static ASTNode* file_scope_optional_const(ASTNode* program, const char* name) {
    for (int i = 0; program && name && i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (cd && cd->type == AST_EXPORT_STATEMENT && cd->child_count > 0) cd = cd->children[0];
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value || cd->child_count == 0 ||
            strcmp(cd->value, name) != 0) continue;
        if (cd->annotation && strcmp(cd->annotation, "global_var") == 0) return NULL;
        return cd->node_type && cd->node_type->kind == TYPE_OPTIONAL ? cd : NULL;
    }
    return NULL;
}

/* An optional constant's or module `var`'s initializer, as an initializer
 * list (#2800, #2807): `none` is `{0}`, a value of the payload's type is
 * wrapped, `{ .has = 1, .val = ... }`. #3049: an optional constant named
 * there is already an optional: it was wrapped again, an `ae_opt_int` given
 * for the `int` inside. It is written as that constant's own initializer, a
 * constant expression where its static object is not (#2799). */
static void emit_static_optional_init(CodeGenerator* gen, ASTNode* v, int depth) {
    if (v->type == AST_NONE_LITERAL) {
        fprintf(gen->output, "{0}");
        return;
    }
    ASTNode* named = (v->type == AST_IDENTIFIER && depth < 64)
                         ? file_scope_optional_const(gen->program, v->value) : NULL;
    if (named) {
        emit_static_optional_init(gen, named->children[0], depth + 1);
        return;
    }
    fprintf(gen->output, "{ .has = 1, .val = ");
    if (v->type == AST_STRUCT_LITERAL) emit_static_struct_init(gen, v);
    else generate_expression(gen, v);
    fprintf(gen->output, " }");
}

static void emit_module_global_vars_inner(CodeGenerator* gen, ASTNode* program);

static void emit_module_global_vars(CodeGenerator* gen, ASTNode* program) {
    /* A static's initializer is a constant expression (#2799). */
    gen->in_const_init = 1;
    emit_module_global_vars_inner(gen, program);
    gen->in_const_init = 0;
}

static void emit_module_global_vars_inner(CodeGenerator* gen, ASTNode* program) {
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (!cd || cd->type != AST_CONST_DECLARATION || !cd->value ||
            cd->child_count == 0 || cd->no_static) continue;
        int is_var = cd->annotation && strcmp(cd->annotation, "global_var") == 0;
        if (!is_var && !fn_const_decl(cd)) continue;
        codegen_note_diag_pos(cd);
        codegen_note_diag_func(NULL);
        if (!is_var) {
            /* #2648: a function-valued const, read-only: a typed fn
             * pointer's `void*`, or a closure of a named function. */
            if (is_fnptr_const_decl(cd))
                fprintf(gen->output, "static void* const %s = ", cd->value);
            else
                fprintf(gen->output, "static const %s %s = ", get_c_type(cd->node_type), cd->value);
            if (!emit_static_fn_value_init(gen, cd->children[0]))
                generate_expression(gen, cd->children[0]);
            fprintf(gen->output, ";\n");
            continue;
        }
        const char* ctype = get_c_type(cd->node_type);
        /* #3522: a string var has a lock of its own, held by every load
         * that takes a reference and by every store. */
        if (cd->node_type && cd->node_type->kind == TYPE_STRING)
            fprintf(gen->output, "static AETHER_MAYBE_UNUSED atomic_flag %s = ATOMIC_FLAG_INIT;\n",
                    module_string_var_lock(cd->value));
        /* #3568: so has a slice var: a read takes a reference under it, and
         * a store swaps the slice in under it. */
        else if (type_is_slice(cd->node_type))
            fprintf(gen->output, "static AETHER_MAYBE_UNUSED atomic_flag %s = ATOMIC_FLAG_INIT;\n",
                    module_string_var_lock(cd->value));
        fprintf(gen->output, "static %s %s = ", ctype, cd->value);
        if (cd->node_type && cd->node_type->kind == TYPE_OPTIONAL) {
            /* #2800: an optional's constant is its own struct: `none`
             * (or no initialiser) is `{0}`, a value `{ .has = 1, .val =
             * ... }`, a struct literal's as its initializer list. The
             * value was given bare, which C does not take for the struct. */
            emit_static_optional_init(gen, cd->children[0], 0);
        } else if (cd->children[0]->type == AST_NULL_LITERAL &&
            strcmp(ctype, "_AeClosure") == 0) {
            /* #2525: a `var name: fn = null` global starts as the
             * zero closure (no body, no env); `NULL` is not an
             * initializer for the struct. A function binds it later. */
            fprintf(gen->output, "{0}");
        } else if (cd->children[0]->type == AST_STRUCT_LITERAL) {
            /* #2590: a struct literal of constants (the type checker
             * admits no other here) as an initializer list. */
            emit_static_struct_init(gen, cd->children[0]);
        } else if (is_empty_slice_value(cd->children[0])) {
            /* #2767: `null` or `[]` into a `T[]` global: the empty slice,
             * as a constant; aether_slice_make is a call C refuses here. */
            fprintf(gen->output, "{0}");
        } else if (!emit_static_fn_value_init(gen, cd->children[0])) {
            generate_expression(gen, cd->children[0]);
        }
        fprintf(gen->output, ";\n");
    }
}

/* windows.h squats on a handful of ordinary words as object-like macros, and
 * an Aether program that names a constant after one of them emits C the
 * preprocessor then mangles beyond recognition. contrib/tinyweb declares the
 * HTTP verbs -- `const DELETE = 4` -- and winnt.h defines DELETE as
 * 0x00010000L, so codegen produced
 *
 *     static const int 0x00010000L = (4);
 *     error: expected identifier or '(' before numeric constant
 *
 * naming a line the author did not write. NOMINMAX in the prelude is the same
 * problem already solved for min/max; these are the rest of the set that
 * collides with plausible identifiers. Undef'd rather than renamed because the
 * Aether name is legitimate -- DELETE is what the HTTP verb is called.
 *
 * Emitted after the last include, whichever header brought windows.h in: the
 * program TU does not include it itself (#2673), a module's @c_include header
 * still can, and an undef ahead of that include would undo nothing.
 * Undefining a name nothing defined is harmless.
 *
 * Safe for the generated TU: it is program code, not a Win32 API consumer.
 * Anything here that does call the API goes through the runtime, which is
 * compiled separately with windows.h intact. */
static void emit_windows_macro_undefs(CodeGenerator* gen) {
    print_line(gen, "#ifdef _WIN32");
    print_line(gen, "#undef DELETE");
    print_line(gen, "#undef ERROR");
    print_line(gen, "#undef IN");
    print_line(gen, "#undef OUT");
    print_line(gen, "#undef OPTIONAL");
    print_line(gen, "#undef CONST");
    print_line(gen, "#undef interface");
    print_line(gen, "#undef small");
    print_line(gen, "#undef near");
    print_line(gen, "#undef far");
    /* NEAR and FAR spell near and far, 16-bit pointer qualifiers that expand
     * to nothing now (#2292). */
    print_line(gen, "#undef NEAR");
    print_line(gen, "#undef FAR");
    print_line(gen, "#endif");
    /* #2799: MSVC's <stdlib.h> defines `min` and `max` as function-like
     * macros whatever NOMINMAX says (that is windows.h's), so a program's
     * own `max(a, b)` was rewritten into C2059 at its parameter list. */
    print_line(gen, "#ifdef _MSC_VER");
    print_line(gen, "#undef min");
    print_line(gen, "#undef max");
    print_line(gen, "#endif");
}

/* #3524: `/` and `%` on integer lanes, with the scalar rules lane by lane
 * (emit_int_edge_helpers): a zero divisor in any lane panics with `where`,
 * which names the category `division_by_zero` and the operation's source
 * position; a lane's most negative value divided by -1 is itself, and its
 * remainder 0. C leaves both undefined for a vector as for a scalar (x86
 * traps). Plain code over the lanes, which every compiler that has the
 * vector extensions takes, in the four-lane and in both eight-lane forms;
 * x86 and NEON have no instruction that divides integer lanes, so the
 * compiler split a vector division into one division per lane anyway.
 * A constant scalar divisor other than 0 and -1 never comes here and keeps
 * C's operator, which the compiler turns into a multiply per lane
 * (lane_int_div_applies, codegen_expr.c). The eight-lane pair is in
 * emit_lanes8_block. */
static void emit_lane_int_div_helpers(CodeGenerator* gen) {
    static const struct { const char* p; const char* v; const char* e; const char* u; int n; } k[] = {
        { "i32x4", "AeI32x4", "int32_t", "uint32_t", 4 },
        { "i64x2", "AeI64x2", "int64_t", "uint64_t", 2 },
        { "i16x8", "AeI16x8", "int16_t", "uint16_t", 8 },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        fprintf(gen->output,
                "static inline AETHER_MAYBE_UNUSED %s _ae_%s_div_checked(%s a, %s b, const char* where) {\n"
                "    %s r = a;\n"
                "    for (int i = 0; i < %d; i++) {\n"
                "        if (b[i] == 0) aether_panic(where);\n"
                "        r[i] = b[i] == -1 ? (%s)((%s)0 - (%s)a[i]) : (%s)(a[i] / b[i]);\n"
                "    }\n"
                "    return r;\n"
                "}\n",
                k[i].v, k[i].p, k[i].v, k[i].v, k[i].v, k[i].n, k[i].e, k[i].u, k[i].u, k[i].e);
        fprintf(gen->output,
                "static inline AETHER_MAYBE_UNUSED %s _ae_%s_mod_checked(%s a, %s b, const char* where) {\n"
                "    %s r = a;\n"
                "    for (int i = 0; i < %d; i++) {\n"
                "        if (b[i] == 0) aether_panic(where);\n"
                "        r[i] = b[i] == -1 ? (%s)0 : (%s)(a[i] %% b[i]);\n"
                "    }\n"
                "    return r;\n"
                "}\n",
                k[i].v, k[i].p, k[i].v, k[i].v, k[i].v, k[i].n, k[i].e, k[i].e);
    }
}

/* #2428: the eight-lane types and every helper they are built from, one
   block. generate_program emits it once in the prelude, where
   AETHER_LANES8_NATIVE says what the build's flags give (AVX2: one 256-bit
   register; anything else: two four-lane halves). A module imported at a
   target (#2607, `@target("avx2") import m as alias`) is emitted a second
   time inside a region compiled for that target, and the region emits this
   block again under its own names (lane_region_open), so the copy's lanes are
   native while the rest of the program keeps the build's form. Everything an
   f32x8 or i32x8 operation lowers to must be in here, and named in
   LANES8_NAMES below, or the region's copy would collide with the prelude's
   or miss its own. */
static void emit_lanes8_block(CodeGenerator* gen) {
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "typedef float   AeF32x8 __attribute__((vector_size(32), aligned(16)));");
    print_line(gen, "typedef int32_t AeI32x8 __attribute__((vector_size(32), aligned(16)));");
    print_line(gen, "#else");
    print_line(gen, "typedef struct { AeF32x4 lo, hi; } AeF32x8;");
    print_line(gen, "typedef struct { AeI32x4 lo, hi; } AeI32x8;");
    print_line(gen, "#endif");
    /* `.x` .. `.w` name lanes 0-3, which in the halves form all live in
       `.lo`. The macro is an lvalue in both forms, so `v.x = 1.0` and
       `v.y += d` work as on f32x4. */
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "#  define _AE_LANE8_LOW(v, i) ((v)[i])");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_LANE8_LOW(v, i) ((v).lo[i])");
    print_line(gen, "#endif");
    /* #2428: f32x8 and its i32x8 mask, the f32x4 surface at twice the
       width, each with a native body (AVX2) and a two-halves body (see the
       typedefs). Sums add lanes 0..7 in order, as a scalar loop would, so a
       sum is the same bits in either form and on every instruction set. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_splat(float v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8){v, v, v, v, v, v, v, v};");
    print_line(gen, "#else");
    print_line(gen, "    AeF32x4 h = _ae_f32x4_splat(v); return (AeF32x8){h, h};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_set(float a, float b, float c, float d, float e, float f, float g, float h) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8){a, b, c, d, e, f, g, h};");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_set(a, b, c, d), _ae_f32x4_set(e, f, g, h)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_splat(int v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeI32x8){v, v, v, v, v, v, v, v};");
    print_line(gen, "#else");
    print_line(gen, "    AeI32x4 h = _ae_i32x4_splat(v); return (AeI32x8){h, h};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_load(void* p, int64_t i) { AeF32x8 v; memcpy(&v, (char*)p + (size_t)i * 4u, 32); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_f32x8_store(void* p, int64_t i, AeF32x8 v) { memcpy((char*)p + (size_t)i * 4u, &v, 32); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x8_lane(AeF32x8 v, int64_t i) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[i & 7];");
    print_line(gen, "#else");
    print_line(gen, "    return (i & 7) < 4 ? v.lo[i & 3] : v.hi[i & 3];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i32x8_lane(AeI32x8 v, int64_t i) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[i & 7];");
    print_line(gen, "#else");
    print_line(gen, "    return (i & 7) < 4 ? v.lo[i & 3] : v.hi[i & 3];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x8_sum(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];");
    print_line(gen, "#else");
    print_line(gen, "    return v.lo[0] + v.lo[1] + v.lo[2] + v.lo[3] + v.hi[0] + v.hi[1] + v.hi[2] + v.hi[3];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_add(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a + b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.lo + b.lo, a.hi + b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_sub(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a - b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.lo - b.lo, a.hi - b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_mul(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a * b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.lo * b.lo, a.hi * b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_div(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a / b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.lo / b.lo, a.hi / b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_add(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a + b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo + b.lo, a.hi + b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_sub(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a - b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo - b.lo, a.hi - b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_mul(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a * b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo * b.lo, a.hi * b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_div(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a / b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo / b.lo, a.hi / b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_mod(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a %% b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo %% b.lo, a.hi %% b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #3524: `/` and `%` with the scalar rules lane by lane, as the four-lane
       helpers have them (emit_lane_int_div_helpers); the two above are what a
       constant divisor other than 0 and -1 keeps. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_div_checked(AeI32x8 a, AeI32x8 b, const char* where) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeI32x8 r = a;");
    print_line(gen, "    for (int i = 0; i < 8; i++) {");
    print_line(gen, "        if (b[i] == 0) aether_panic(where);");
    print_line(gen, "        r[i] = b[i] == -1 ? (int32_t)((uint32_t)0 - (uint32_t)a[i]) : (int32_t)(a[i] / b[i]);");
    print_line(gen, "    }");
    print_line(gen, "    return r;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){_ae_i32x4_div_checked(a.lo, b.lo, where), _ae_i32x4_div_checked(a.hi, b.hi, where)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_mod_checked(AeI32x8 a, AeI32x8 b, const char* where) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeI32x8 r = a;");
    print_line(gen, "    for (int i = 0; i < 8; i++) {");
    print_line(gen, "        if (b[i] == 0) aether_panic(where);");
    print_line(gen, "        r[i] = b[i] == -1 ? (int32_t)0 : (int32_t)(a[i] %% b[i]);");
    print_line(gen, "    }");
    print_line(gen, "    return r;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){_ae_i32x4_mod_checked(a.lo, b.lo, where), _ae_i32x4_mod_checked(a.hi, b.hi, where)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_and(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a & b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo & b.lo, a.hi & b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_or(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a | b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo | b.lo, a.hi | b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_neg(AeF32x8 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return -a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){-a.lo, -a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_neg(AeI32x8 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return -a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){-a.lo, -a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_not(AeI32x8 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return ~a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){~a.lo, ~a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_lt(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a < b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo < b.lo, a.hi < b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_lt(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a < b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo < b.lo, a.hi < b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_le(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a <= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo <= b.lo, a.hi <= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_le(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a <= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo <= b.lo, a.hi <= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_gt(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a > b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo > b.lo, a.hi > b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_gt(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a > b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo > b.lo, a.hi > b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_ge(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a >= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo >= b.lo, a.hi >= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_ge(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a >= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo >= b.lo, a.hi >= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_eq(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a == b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo == b.lo, a.hi == b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_eq(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a == b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo == b.lo, a.hi == b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_ne(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a != b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo != b.lo, a.hi != b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_ne(AeI32x8 a, AeI32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a != b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){a.lo != b.lo, a.hi != b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "typedef union { AeF32x8 f; AeI32x8 i; } _AeF32x8Bits;");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_select(AeI32x8 m, AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    _AeF32x8Bits av, bv, rv; av.f = a; bv.f = b; rv.i = (m & av.i) | (~m & bv.i); return rv.f;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_select(m.lo, a.lo, b.lo), _ae_f32x4_select(m.hi, a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #3815: one VMINPS / VMAXPS natively, with the operand order that is
       `a < b ? a : b` (see _ae_f32x4_min); two of the four-lane form in
       halves. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_min(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8)__builtin_ia32_minps256(a, b);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_min(a.lo, b.lo), _ae_f32x4_min(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_max(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8)__builtin_ia32_maxps256(a, b);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_max(a.lo, b.lo), _ae_f32x4_max(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_sqrt(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE && AETHER_LANE_ELEMENTWISE");
    print_line(gen, "    return __builtin_elementwise_sqrt(v);");
    print_line(gen, "#elif AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8)__builtin_ia32_sqrtps256(v);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_sqrt(v.lo), _ae_f32x4_sqrt(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_abs(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    _AeF32x8Bits b, r; b.f = v; r.i = b.i & _ae_i32x8_splat(0x7fffffff); return r.f;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_abs(v.lo), _ae_f32x4_abs(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i32x8_any(AeI32x8 m) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (m[0] | m[1] | m[2] | m[3] | m[4] | m[5] | m[6] | m[7]) != 0;");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_i32x4_any(m.lo | m.hi);");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i32x8_all(AeI32x8 m) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return m[0] != 0 && m[1] != 0 && m[2] != 0 && m[3] != 0 && m[4] != 0 && m[5] != 0 && m[6] != 0 && m[7] != 0;");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_i32x4_all(m.lo) && _ae_i32x4_all(m.hi);");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #2550: moves between lanes, the six patterns an 8x8 transpose is made
       of (Box3D's b3TransposeW8: unpacklo/unpackhi, shuffle 0x44/0xEE,
       permute2f128 0x20/0x31). The first four work within each 128-bit
       half, as AVX's own do, so each is one instruction natively and one
       per half in the halves form; the last two pick whole halves, a
       register move there. Fixed patterns rather than an immediate the
       language cannot promise is constant. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_unpacklo(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 0, 8, 1, 9, 4, 12, 5, 13);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_unpacklo(a.lo, b.lo), _ae_f32x4_unpacklo(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_unpackhi(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 2, 10, 3, 11, 6, 14, 7, 15);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_unpackhi(a.lo, b.lo), _ae_f32x4_unpackhi(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_pairs_lo(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 0, 1, 8, 9, 4, 5, 12, 13);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_pairs_lo(a.lo, b.lo), _ae_f32x4_pairs_lo(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_pairs_hi(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 2, 3, 10, 11, 6, 7, 14, 15);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_pairs_hi(a.lo, b.lo), _ae_f32x4_pairs_hi(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_halves_lo(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 0, 1, 2, 3, 8, 9, 10, 11);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.lo, b.lo};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_halves_hi(AeF32x8 a, AeF32x8 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return _AE_SHUFFLE8(a, b, 4, 5, 6, 7, 12, 13, 14, 15);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){a.hi, b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #2603: the same 256 bits read as integers and back (a vector cast of
       the same size is a reinterpretation, not a conversion), the integer
       lanes built from eight values, and the smallest and largest lane in a
       fixed order: lane i against lane i + 4, then as reduce_min4 does, so
       the answer is the same bits in both forms and for any NaN. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_f32x8_bits(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeI32x8)v;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){_ae_f32x4_bits(v.lo), _ae_f32x4_bits(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x8 _ae_f32x8_from_bits(AeI32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF32x8)v;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF32x8){_ae_f32x4_from_bits(v.lo), _ae_f32x4_from_bits(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x8 _ae_i32x8_set(int a, int b, int c, int d, int e, int f, int g, int h) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeI32x8){a, b, c, d, e, f, g, h};");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI32x8){_ae_i32x4_set(a, b, c, d), _ae_i32x4_set(e, f, g, h)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x8_reduce_min(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeF32x4 lo, hi; memcpy(&lo, &v, 16); memcpy(&hi, (char*)&v + 16, 16); return _ae_f32x4_reduce_min(_ae_f32x4_min(lo, hi));");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_f32x4_reduce_min(_ae_f32x4_min(v.lo, v.hi));");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x8_reduce_max(AeF32x8 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeF32x4 lo, hi; memcpy(&lo, &v, 16); memcpy(&hi, (char*)&v + 16, 16); return _ae_f32x4_reduce_max(_ae_f32x4_max(lo, hi));");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_f32x4_reduce_max(_ae_f32x4_max(v.lo, v.hi));");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #4081: f64x4 and its i64x4 mask, the f64x2 surface at twice the width
       (and i64x4 the integer lanes i32x8 has), in the same two forms as
       f32x8: one 256-bit register under AETHER_LANES8_NATIVE, two f64x2
       halves otherwise. min and max are VMINPD / VMAXPD natively, whose
       operand order is `a < b ? a : b`, f64x2's rule; a sum adds lanes 0..3
       in order. No operation fuses a multiply and an add, so a lane holds
       what scalar double code computes, in either form. `.x` .. `.w` name
       the four lanes: an lvalue in both forms (_AE_LANE4D). */
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "typedef double  AeF64x4 __attribute__((vector_size(32), aligned(16)));");
    print_line(gen, "typedef int64_t AeI64x4 __attribute__((vector_size(32), aligned(16)));");
    print_line(gen, "#else");
    print_line(gen, "typedef struct { AeF64x2 lo, hi; } AeF64x4;");
    print_line(gen, "typedef struct { AeI64x2 lo, hi; } AeI64x4;");
    print_line(gen, "#endif");
    print_line(gen, "#define _AE_LANE4D_H0(v) ((v).lo[0])");
    print_line(gen, "#define _AE_LANE4D_H1(v) ((v).lo[1])");
    print_line(gen, "#define _AE_LANE4D_H2(v) ((v).hi[0])");
    print_line(gen, "#define _AE_LANE4D_H3(v) ((v).hi[1])");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "#  define _AE_LANE4D(v, i) ((v)[i])");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_LANE4D(v, i) _AE_LANE4D_H##i(v)");
    print_line(gen, "#endif");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_splat(double v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF64x4){v, v, v, v};");
    print_line(gen, "#else");
    print_line(gen, "    AeF64x2 h = _ae_f64x2_splat(v); return (AeF64x4){h, h};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_set(double a, double b, double c, double d) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF64x4){a, b, c, d};");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_set(a, b), _ae_f64x2_set(c, d)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_splat(int64_t v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeI64x4){v, v, v, v};");
    print_line(gen, "#else");
    print_line(gen, "    AeI64x2 h = {v, v}; return (AeI64x4){h, h};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_set(int64_t a, int64_t b, int64_t c, int64_t d) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeI64x4){a, b, c, d};");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){(AeI64x2){a, b}, (AeI64x2){c, d}};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_load(void* p, int64_t i) { AeF64x4 v; memcpy(&v, (char*)p + (size_t)i * 8u, 32); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_f64x4_store(void* p, int64_t i, AeF64x4 v) { memcpy((char*)p + (size_t)i * 8u, &v, 32); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED double _ae_f64x4_lane(AeF64x4 v, int64_t i) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[i & 3];");
    print_line(gen, "#else");
    print_line(gen, "    return (i & 3) < 2 ? v.lo[i & 1] : v.hi[i & 1];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i64x4_lane(AeI64x4 v, int64_t i) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[i & 3];");
    print_line(gen, "#else");
    print_line(gen, "    return (i & 3) < 2 ? v.lo[i & 1] : v.hi[i & 1];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED double _ae_f64x4_sum(AeF64x4 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return v[0] + v[1] + v[2] + v[3];");
    print_line(gen, "#else");
    print_line(gen, "    return v.lo[0] + v.lo[1] + v.hi[0] + v.hi[1];");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_add(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a + b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){a.lo + b.lo, a.hi + b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_sub(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a - b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){a.lo - b.lo, a.hi - b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_mul(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a * b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){a.lo * b.lo, a.hi * b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_div(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a / b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){a.lo / b.lo, a.hi / b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_add(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a + b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo + b.lo, a.hi + b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_sub(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a - b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo - b.lo, a.hi - b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_mul(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a * b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo * b.lo, a.hi * b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_div(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a / b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo / b.lo, a.hi / b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_mod(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a %% b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo %% b.lo, a.hi %% b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_div_checked(AeI64x4 a, AeI64x4 b, const char* where) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeI64x4 r = a;");
    print_line(gen, "    for (int i = 0; i < 4; i++) {");
    print_line(gen, "        if (b[i] == 0) aether_panic(where);");
    print_line(gen, "        r[i] = b[i] == -1 ? (int64_t)((uint64_t)0 - (uint64_t)a[i]) : (int64_t)(a[i] / b[i]);");
    print_line(gen, "    }");
    print_line(gen, "    return r;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){_ae_i64x2_div_checked(a.lo, b.lo, where), _ae_i64x2_div_checked(a.hi, b.hi, where)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_mod_checked(AeI64x4 a, AeI64x4 b, const char* where) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    AeI64x4 r = a;");
    print_line(gen, "    for (int i = 0; i < 4; i++) {");
    print_line(gen, "        if (b[i] == 0) aether_panic(where);");
    print_line(gen, "        r[i] = b[i] == -1 ? (int64_t)0 : (int64_t)(a[i] %% b[i]);");
    print_line(gen, "    }");
    print_line(gen, "    return r;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){_ae_i64x2_mod_checked(a.lo, b.lo, where), _ae_i64x2_mod_checked(a.hi, b.hi, where)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_and(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a & b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo & b.lo, a.hi & b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_or(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a | b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo | b.lo, a.hi | b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_neg(AeF64x4 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return -a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){-a.lo, -a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_neg(AeI64x4 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return -a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){-a.lo, -a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_not(AeI64x4 a) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return ~a;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){~a.lo, ~a.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_lt(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a < b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo < b.lo, a.hi < b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_lt(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a < b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo < b.lo, a.hi < b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_le(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a <= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo <= b.lo, a.hi <= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_le(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a <= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo <= b.lo, a.hi <= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_gt(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a > b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo > b.lo, a.hi > b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_gt(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a > b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo > b.lo, a.hi > b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_ge(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a >= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo >= b.lo, a.hi >= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_ge(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a >= b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo >= b.lo, a.hi >= b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_eq(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a == b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo == b.lo, a.hi == b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_eq(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a == b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo == b.lo, a.hi == b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_f64x4_ne(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a != b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo != b.lo, a.hi != b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x4 _ae_i64x4_ne(AeI64x4 a, AeI64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return a != b;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeI64x4){a.lo != b.lo, a.hi != b.hi};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "typedef union { AeF64x4 f; AeI64x4 i; } _AeF64x4Bits;");
    print_line(gen, "#endif");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_select(AeI64x4 m, AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    _AeF64x4Bits av, bv, rv; av.f = a; bv.f = b; rv.i = (m & av.i) | (~m & bv.i); return rv.f;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_select(m.lo, a.lo, b.lo), _ae_f64x2_select(m.hi, a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_min(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF64x4)__builtin_ia32_minpd256(a, b);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_min(a.lo, b.lo), _ae_f64x2_min(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_max(AeF64x4 a, AeF64x4 b) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF64x4)__builtin_ia32_maxpd256(a, b);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_max(a.lo, b.lo), _ae_f64x2_max(a.hi, b.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_sqrt(AeF64x4 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE && AETHER_LANE_ELEMENTWISE");
    print_line(gen, "    return __builtin_elementwise_sqrt(v);");
    print_line(gen, "#elif AETHER_LANES8_NATIVE");
    print_line(gen, "    return (AeF64x4)__builtin_ia32_sqrtpd256(v);");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_sqrt(v.lo), _ae_f64x2_sqrt(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x4 _ae_f64x4_abs(AeF64x4 v) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    _AeF64x4Bits b, r; b.f = v; r.i = b.i & _ae_i64x4_splat(0x7fffffffffffffffLL); return r.f;");
    print_line(gen, "#else");
    print_line(gen, "    return (AeF64x4){_ae_f64x2_abs(v.lo), _ae_f64x2_abs(v.hi)};");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i64x4_any(AeI64x4 m) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return (m[0] | m[1] | m[2] | m[3]) != 0;");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_i64x2_any(m.lo | m.hi);");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i64x4_all(AeI64x4 m) {");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "    return m[0] != 0 && m[1] != 0 && m[2] != 0 && m[3] != 0;");
    print_line(gen, "#else");
    print_line(gen, "    return _ae_i64x2_all(m.lo) && _ae_i64x2_all(m.hi);");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* #2607: whether the code calling it holds an f32x8 in one register:
       the build's answer in the prelude, and 1 in the copy a target region
       emits, which is how a test tells the two copies apart. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_lanes8_native(void) { return AETHER_LANES8_NATIVE; }");
}

/* Every name emit_lanes8_block defines. A target region (#2607) maps each to
   a copy of its own with a `#define`, then emits the block again; a name
   missing here would be defined twice and fail the C compile, which the
   target import tests would show at once. */
static const char* const LANES8_NAMES[] = {
    "AeF32x8", "AeI32x8", "_AeF32x8Bits",
    "_ae_f32x8_splat", "_ae_f32x8_set", "_ae_i32x8_splat", "_ae_i32x8_set",
    "_ae_f32x8_load", "_ae_f32x8_store", "_ae_f32x8_lane", "_ae_i32x8_lane", "_ae_f32x8_sum",
    "_ae_f32x8_add", "_ae_f32x8_sub", "_ae_f32x8_mul", "_ae_f32x8_div",
    "_ae_i32x8_add", "_ae_i32x8_sub", "_ae_i32x8_mul", "_ae_i32x8_div", "_ae_i32x8_mod",
    "_ae_i32x8_div_checked", "_ae_i32x8_mod_checked",
    "_ae_i32x8_and", "_ae_i32x8_or", "_ae_f32x8_neg", "_ae_i32x8_neg", "_ae_i32x8_not",
    "_ae_f32x8_lt", "_ae_i32x8_lt", "_ae_f32x8_le", "_ae_i32x8_le", "_ae_f32x8_gt", "_ae_i32x8_gt",
    "_ae_f32x8_ge", "_ae_i32x8_ge", "_ae_f32x8_eq", "_ae_i32x8_eq", "_ae_f32x8_ne", "_ae_i32x8_ne",
    "_ae_f32x8_select", "_ae_f32x8_min", "_ae_f32x8_max", "_ae_f32x8_sqrt", "_ae_f32x8_abs",
    "_ae_i32x8_any", "_ae_i32x8_all",
    "_ae_f32x8_unpacklo", "_ae_f32x8_unpackhi", "_ae_f32x8_pairs_lo", "_ae_f32x8_pairs_hi",
    "_ae_f32x8_halves_lo", "_ae_f32x8_halves_hi",
    "_ae_f32x8_bits", "_ae_f32x8_from_bits", "_ae_f32x8_reduce_min", "_ae_f32x8_reduce_max",
    "AeF64x4", "AeI64x4", "_AeF64x4Bits",
    "_ae_f64x4_splat", "_ae_f64x4_set", "_ae_i64x4_splat", "_ae_i64x4_set", "_ae_f64x4_load",
    "_ae_f64x4_store", "_ae_f64x4_lane", "_ae_i64x4_lane", "_ae_f64x4_sum", "_ae_f64x4_add",
    "_ae_f64x4_sub", "_ae_f64x4_mul", "_ae_f64x4_div", "_ae_i64x4_add", "_ae_i64x4_sub",
    "_ae_i64x4_mul", "_ae_i64x4_div", "_ae_i64x4_mod", "_ae_i64x4_div_checked",
    "_ae_i64x4_mod_checked", "_ae_i64x4_and", "_ae_i64x4_or", "_ae_f64x4_neg", "_ae_i64x4_neg",
    "_ae_i64x4_not", "_ae_f64x4_lt", "_ae_i64x4_lt", "_ae_f64x4_le", "_ae_i64x4_le",
    "_ae_f64x4_gt", "_ae_i64x4_gt", "_ae_f64x4_ge", "_ae_i64x4_ge", "_ae_f64x4_eq",
    "_ae_i64x4_eq", "_ae_f64x4_ne", "_ae_i64x4_ne", "_ae_f64x4_select", "_ae_f64x4_min",
    "_ae_f64x4_max", "_ae_f64x4_sqrt", "_ae_f64x4_abs", "_ae_i64x4_any", "_ae_i64x4_all",
    "_ae_lanes8_native",
};

/* #2607: a module imported at a target, `@target("avx2") import m as m8`, is
 * a second copy of `m` (module `m__avx2`, its own namespace) whose functions
 * the program emits inside a region compiled for AVX2: a GCC `#pragma GCC
 * target`, a Clang `#pragma clang attribute`. An f32x8 is a different C type
 * in the two copies (one register there, two halves in a default build), so
 * the region maps the eight-lane names (LANES8_NAMES) and the lane structs
 * the copy's functions use to names of their own with `#define`, and the
 * first region emits the lane block and those structs again under them. The
 * copy's code then reads exactly as the plain copy's does, and only its
 * types differ. Where AETHER_LANE_TARGET_AVX2 is 0 (not GCC or Clang on x86,
 * or the AETHER_GCC_COMPAT=0 path) the region is plain code with no target
 * attribute: the copy is a second ordinary copy, and off x86 it is never
 * chosen (lanes.cpu_has_avx2() is false). */
typedef struct {
    /* The copies' structs holding lanes, every one (#3574): past 512 the
     * rest were not remapped, so the copy's code named the plain copy's
     * struct, whose lanes are another C type. */
    const char** structs;
    int struct_count;
    int struct_cap;
    int any;        /* a module was imported at a target */
    int defined;    /* the block and the structs went out in a region */
    int open;
} LaneRegions;
static LaneRegions g_lane_regions;

/* The target of the module a merged declaration came from, or NULL. */
static const char* decl_lane_target(const ASTNode* decl) {
    if (!decl || !decl->origin_module) return NULL;
    AetherModule* m = module_find(decl->origin_module);
    return m ? m->lane_target : NULL;
}

/* The structs one type_holds_lanes8 query has entered, each once, so a
 * struct that reaches itself through a pointer ends the walk (#3574): a
 * depth of 24 stood for that, and lanes in a struct 25 deep were taken for
 * none, so a value holding them crossed between the copies unrefused. */
typedef struct {
    const char** v;
    int n, cap;
} LaneSeen;

static int lane_seen_enter(LaneSeen* s, const char* name) {
    for (int i = 0; i < s->n; i++)
        if (strcmp(s->v[i], name) == 0) return 0;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->v = (const char**)aether_xrealloc((void*)s->v, sizeof(char*) * (size_t)s->cap);
    }
    s->v[s->n++] = name;
    return 1;
}

static int type_holds_lanes8_in(ASTNode* program, Type* t, LaneSeen* seen) {
    if (!t) return 0;
    switch (t->kind) {
        case TYPE_F32X8: case TYPE_I32X8: case TYPE_F64X4: case TYPE_I64X4: return 1;
        case TYPE_ARRAY: case TYPE_PTR: case TYPE_OPTIONAL: case TYPE_ISOLATED:
            return type_holds_lanes8_in(program, t->element_type, seen);
        case TYPE_TUPLE:
            for (int i = 0; i < t->tuple_count; i++)
                if (type_holds_lanes8_in(program, t->tuple_types[i], seen)) return 1;
            return 0;
        case TYPE_STRUCT: {
            ASTNode* sd = t->struct_name ? find_struct_definition_by_name(program, t->struct_name) : NULL;
            if (!sd || !sd->value || !lane_seen_enter(seen, sd->value)) return 0;
            for (int f = 0; f < sd->child_count; f++) {
                ASTNode* fld = sd->children[f];
                if (fld && fld->type == AST_STRUCT_FIELD &&
                    type_holds_lanes8_in(program, fld->node_type, seen)) return 1;
            }
            return 0;
        }
        default: return 0;
    }
}

/* Does a value of this type hold an f32x8 or i32x8, directly, in a struct
 * field, through a pointer, in an array, a tuple or an optional? Such a
 * value has a different C type in the two copies. */
static int type_holds_lanes8(ASTNode* program, Type* t) {
    LaneSeen seen = {NULL, 0, 0};
    int holds = type_holds_lanes8_in(program, t, &seen);
    free((void*)seen.v);
    return holds;
}
static int lane_region_struct_listed(const char* name) {
    for (int i = 0; i < g_lane_regions.struct_count; i++)
        if (strcmp(g_lane_regions.structs[i], name) == 0) return 1;
    return 0;
}

static void lane_region_error(ASTNode* at, const char* msg, const char* hint) {
    AetherError e = { at ? at->source_file : NULL, NULL, at ? at->line : 0, at ? at->column : 0,
                      msg, hint, NULL, AETHER_ERR_TYPE_MISMATCH };
    aether_error_report(&e);
}

/* Does this signature (a definition's or an extern's) take or give lanes? */
static int sig_holds_lanes8(CodeGenerator* gen, ASTNode* program, ASTNode* fn) {
    if (fn->type == AST_EXTERN_FUNCTION) {
        if (type_holds_lanes8(program, fn->node_type)) return 1;
        for (int i = 0; i < fn->child_count; i++)
            if (fn->children[i] && type_holds_lanes8(program, fn->children[i]->node_type)) return 1;
        return 0;
    }
    if (type_holds_lanes8(program, fn_result_type(gen, fn))) return 1;
    int n = fn_param_count(fn);
    for (int j = 0; j < n; j++)
        if (type_holds_lanes8(program, fn_param_type_at(gen, fn, j))) return 1;
    return 0;
}

/* Is the C function an extern names one of the lane helpers the region maps? */
static int extern_is_lanes8_helper(ASTNode* ext) {
    const char* sym = ext->value;
    if (ext->annotation && strncmp(ext->annotation, "c_symbol:", 9) == 0) sym = ext->annotation + 9;
    for (size_t i = 0; i < sizeof(LANES8_NAMES) / sizeof(LANES8_NAMES[0]); i++)
        if (strcmp(LANES8_NAMES[i], sym) == 0) return 1;
    return 0;
}

/* The checks a call or a closure inside `fn` must pass: lanes cannot cross
 * between the two copies, since each spells them as a different C type. */
static void lane_region_check_body(CodeGenerator* gen, ASTNode* program, ASTNode* fn,
                                   const char* target, ASTNode* node) {
    if (!node) return;
    if (node->type == AST_CLOSURE && target) {
        lane_region_error(node, "a closure inside a module imported at @target",
                          "a closure's body is emitted apart from its function, outside the target's region: make it a function of the module");
        return;
    }
    if (node->type == AST_FUNCTION_CALL && node->value) {
        /* The entry program's qualified calls still read `ns.fn` here (the
         * merged modules' are already `ns_fn`): the definition is `ns_fn`. */
        /* The whole name (#3574): 512 bytes cut a long one, the callee was
         * not found, and lanes crossed unrefused. */
        char* cname = (char*)aether_xrealloc(NULL, strlen(node->value) + 1);
        strcpy(cname, node->value);
        for (char* p = cname; *p; p++) if (*p == '.') *p = '_';
        ASTNode* callee = find_function_definition_by_name(program, cname);
        if (callee) {
            const char* ct = decl_lane_target(callee);
            int same = (!ct && !target) || (ct && target && strcmp(ct, target) == 0);
            /* #3849: C inlines a function only into one compiled for at
             * least its instruction set (GCC refuses always_inline across
             * the mismatch, Clang too). From the copy into the build's own
             * code is that; into the copy from outside it is not. */
            if (ct && !same && fn_is_forced_inline(callee)) {
                /* Named as written after its module: the call's module part
                 * is the copy's registered name by now, not its alias. */
                const char* dot = strrchr(node->value, '.');
                const char* msg = aether_internf(
                    "'%s' is @inline in a module imported at @target(\"%s\") and is called from outside that copy",
                    dot ? dot + 1 : node->value, ct);
                lane_region_error(node, msg,
                                  "C cannot inline code compiled for the target into code compiled without it: "
                                  "call it from inside the copy, or through a function of the copy that is not @inline");
            }
            if (!same && sig_holds_lanes8(gen, program, callee)) {
                const char* msg = "";
                msg = aether_internf("'%s' passes eight-lane values between a module imported at @target(\"%s\") and the build's own code",
                         node->value, ct ? ct : target);
                lane_region_error(node, msg,
                                  "an f32x8 is one register in the @target copy and two halves outside it: call across with scalars, pointers or the plain copy's own functions");
            }
        } else if (target) {
            ASTNode* ext = find_extern_declaration_by_name(program, cname);
            if (ext && !extern_is_lanes8_helper(ext) && sig_holds_lanes8(gen, program, ext)) {
                const char* msg = "";
                msg = aether_internf("'%s' passes eight-lane values to C from a module imported at @target(\"%s\")",
                         node->value, target);
                lane_region_error(node, msg, "C compiled apart takes the build's form of an f32x8, not the target copy's");
            }
        }
        free(cname);
    }
    for (int i = 0; i < node->child_count; i++)
        lane_region_check_body(gen, program, fn, target, node->children[i]);
}

/* Every struct holding lanes that a value of type `t` reaches: the region
 * remaps each one by its merged name. Two modules' identical structs share
 * one name (#2129's scoping), so the copy's functions name the plain copy's
 * struct, and the remap gives them their own. A struct is listed before
 * its fields are walked, and one holding no lanes is not walked, so the
 * walk ends without a depth (#3574): 24 left a struct deeper than that
 * unremapped. */
static void lane_region_note_type(CodeGenerator* gen, ASTNode* program, Type* t) {
    if (!t) return;
    switch (t->kind) {
        case TYPE_ARRAY: case TYPE_PTR: case TYPE_OPTIONAL: case TYPE_ISOLATED:
            lane_region_note_type(gen, program, t->element_type);
            return;
        case TYPE_TUPLE:
            for (int i = 0; i < t->tuple_count; i++)
                lane_region_note_type(gen, program, t->tuple_types[i]);
            return;
        case TYPE_STRUCT: {
            ASTNode* sd = t->struct_name ? find_struct_definition_by_name(program, t->struct_name) : NULL;
            if (!sd || lane_region_struct_listed(sd->value) || !type_holds_lanes8(program, t)) return;
            if (struct_owns_heap_strings(gen, sd)) {
                lane_region_error(sd, "a struct holding eight-lane values and owned strings or closures, used by a module imported at @target",
                                  "the @target copy redefines the lane structs it uses, not their generated retain and drop");
                return;
            }
            if (g_lane_regions.struct_count == g_lane_regions.struct_cap) {
                g_lane_regions.struct_cap = g_lane_regions.struct_cap ? g_lane_regions.struct_cap * 2 : 16;
                g_lane_regions.structs = (const char**)aether_xrealloc(
                    g_lane_regions.structs, sizeof(char*) * (size_t)g_lane_regions.struct_cap);
            }
            g_lane_regions.structs[g_lane_regions.struct_count++] = sd->value;
            for (int f = 0; f < sd->child_count; f++) {
                ASTNode* fld = sd->children[f];
                if (fld && fld->type == AST_STRUCT_FIELD)
                    lane_region_note_type(gen, program, fld->node_type);
            }
            return;
        }
        default: return;
    }
}

static void lane_region_note_node(CodeGenerator* gen, ASTNode* program, ASTNode* n) {
    if (!n) return;
    lane_region_note_type(gen, program, n->node_type);
    for (int i = 0; i < n->child_count; i++) lane_region_note_node(gen, program, n->children[i]);
}

/* Before any emission: the structs the copies' functions remap, and whether
 * the program keeps lanes on their side of the boundary. */
static void lane_region_prepare(CodeGenerator* gen, ASTNode* program) {
    free(g_lane_regions.structs);
    memset(&g_lane_regions, 0, sizeof(g_lane_regions));
    if (!global_module_registry) return;
    for (int m = 0; m < global_module_registry->module_count; m++) {
        AetherModule* mod = global_module_registry->modules[m];
        if (mod && mod->lane_target) g_lane_regions.any = 1;
    }
    if (!g_lane_regions.any) return;
    /* Every top-level body is checked (main, actors, constants' initialisers
     * as well as functions): a call into a copy from any of them crosses. */
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* top = program->children[i];
        if (!top || top->type == AST_IMPORT_STATEMENT || top->type == AST_EXTERN_FUNCTION) continue;
        int is_fn = top->type == AST_FUNCTION_DEFINITION || top->type == AST_BUILDER_FUNCTION;
        const char* target = is_fn ? decl_lane_target(top) : NULL;
        if (target) lane_region_note_node(gen, program, top);
        for (int c = 0; c < top->child_count; c++)
            lane_region_check_body(gen, program, top, target, top->children[c]);
    }
}

static void lane_region_open(CodeGenerator* gen, ASTNode* program, const char* target) {
    (void)target;   /* "avx2", the one the parser accepts */
    print_line(gen, "/* #2607: a module imported at @target(\"avx2\"), compiled for AVX2 */");
    print_line(gen, "#if AETHER_LANE_TARGET_AVX2");
    print_line(gen, "#  if defined(__clang__)");
    print_line(gen, "#    pragma clang attribute push (__attribute__((target(\"avx2\"))), apply_to = function)");
    print_line(gen, "#  else");
    print_line(gen, "#    pragma GCC push_options");
    print_line(gen, "#    pragma GCC target(\"avx2\")");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    print_line(gen, "#pragma push_macro(\"AETHER_LANES8_NATIVE\")");
    print_line(gen, "#pragma push_macro(\"_AE_LANE8_LOW\")");
    print_line(gen, "#pragma push_macro(\"_AE_LANE4D\")");
    print_line(gen, "#undef AETHER_LANES8_NATIVE");
    print_line(gen, "#undef _AE_LANE8_LOW");
    print_line(gen, "#undef _AE_LANE4D");
    print_line(gen, "#if (AETHER_LANE_TARGET_AVX2 || defined(__AVX2__)) && !AETHER_AVX_STACK_UNSAFE");
    print_line(gen, "#  define AETHER_LANES8_NATIVE 1");
    print_line(gen, "#else");
    print_line(gen, "#  define AETHER_LANES8_NATIVE 0");
    print_line(gen, "#endif");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "#  define _AE_LANE8_LOW(v, i) ((v)[i])");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_LANE8_LOW(v, i) ((v).lo[i])");
    print_line(gen, "#endif");
    print_line(gen, "#if AETHER_LANES8_NATIVE");
    print_line(gen, "#  define _AE_LANE4D(v, i) ((v)[i])");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_LANE4D(v, i) _AE_LANE4D_H##i(v)");
    print_line(gen, "#endif");
    for (size_t i = 0; i < sizeof(LANES8_NAMES) / sizeof(LANES8_NAMES[0]); i++)
        print_line(gen, "#define %s %s__avx2", LANES8_NAMES[i], LANES8_NAMES[i]);
    for (int i = 0; i < g_lane_regions.struct_count; i++)
        print_line(gen, "#define %s %s__avx2", g_lane_regions.structs[i], g_lane_regions.structs[i]);
    if (!g_lane_regions.defined) {
        g_lane_regions.defined = 1;
        print_line(gen, "#if AETHER_HAS_LANES");
        emit_lanes8_block(gen);
        print_line(gen, "#endif");
        /* The copy's lane structs, in program order with each one's
         * by-value lane structs ahead of it (emit_value_type_deps' rule). */
        char* state = calloc((size_t)program->child_count + 1, 1);
        int progress = 1;
        while (progress) {
            progress = 0;
            for (int i = 0; i < program->child_count; i++) {
                ASTNode* sd = program->children[i];
                if (state[i] || !sd || sd->type != AST_STRUCT_DEFINITION || !sd->value ||
                    !lane_region_struct_listed(sd->value)) continue;
                int ready = 1;
                for (int f = 0; f < sd->child_count && ready; f++) {
                    ASTNode* fld = sd->children[f];
                    Type* t = fld && fld->type == AST_STRUCT_FIELD ? fld->node_type : NULL;
                    while (t && t->kind == TYPE_ARRAY && t->element_type) t = t->element_type;
                    if (!t || t->kind != TYPE_STRUCT || !t->struct_name ||
                        !lane_region_struct_listed(t->struct_name)) continue;
                    for (int k = 0; k < program->child_count; k++) {
                        ASTNode* dep = program->children[k];
                        if (dep && dep->type == AST_STRUCT_DEFINITION && dep->value &&
                            strcmp(dep->value, t->struct_name) == 0 && !state[k]) ready = 0;
                    }
                }
                if (!ready) continue;
                generate_struct_definition(gen, sd);
                state[i] = 1;
                progress = 1;
            }
        }
        free(state);
    }
    g_lane_regions.open = 1;
}

static void lane_region_close(CodeGenerator* gen) {
    if (!g_lane_regions.open) return;
    for (size_t i = 0; i < sizeof(LANES8_NAMES) / sizeof(LANES8_NAMES[0]); i++)
        print_line(gen, "#undef %s", LANES8_NAMES[i]);
    for (int i = 0; i < g_lane_regions.struct_count; i++)
        print_line(gen, "#undef %s", g_lane_regions.structs[i]);
    print_line(gen, "#pragma pop_macro(\"_AE_LANE4D\")");
    print_line(gen, "#pragma pop_macro(\"_AE_LANE8_LOW\")");
    print_line(gen, "#pragma pop_macro(\"AETHER_LANES8_NATIVE\")");
    print_line(gen, "#if AETHER_LANE_TARGET_AVX2");
    print_line(gen, "#  if defined(__clang__)");
    print_line(gen, "#    pragma clang attribute pop");
    print_line(gen, "#  else");
    print_line(gen, "#    pragma GCC pop_options");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    g_lane_regions.open = 0;
}

/* Open the region before a declaration of a target copy, close it before
 * anything else, so the region holds the copy's functions and nothing more. */
static void lane_region_at(CodeGenerator* gen, ASTNode* program, ASTNode* decl) {
    if (!g_lane_regions.any) return;
    const char* target = (decl && (decl->type == AST_FUNCTION_DEFINITION ||
                                   decl->type == AST_BUILDER_FUNCTION))
                             ? decl_lane_target(decl) : NULL;
    if (target && !g_lane_regions.open) lane_region_open(gen, program, target);
    else if (!target && g_lane_regions.open) lane_region_close(gen);
}

/* #2799: does a type in `t` hold a lane type (f32x4 and the rest)? */
static int type_has_lane(const Type* t, int depth) {
    if (!t || depth > 16) return 0;
    if (t->kind >= TYPE_F32X4 && t->kind <= TYPE_I64X4) return 1;
    if (type_has_lane(t->element_type, depth + 1)) return 1;
    for (int i = 0; t->kind == TYPE_TUPLE && i < t->tuple_count; i++)
        if (type_has_lane(t->tuple_types[i], depth + 1)) return 1;
    /* A function type's parameters and result (#3839's review): an extern
     * taking a `fn(f32x4) -> f32x4` callback names AeF32x4 in its C, so its
     * program needs the lane block though no value of its own is a lane. */
    for (int i = 0; t->param_types && i < t->param_count; i++)
        if (type_has_lane(t->param_types[i], depth + 1)) return 1;
    if (type_has_lane(t->return_type, depth + 1)) return 1;
    return 0;
}

/* #2799: does anything in the program have a lane type? */
static int program_uses_lanes(const ASTNode* n) {
    if (!n) return 0;
    if (type_has_lane(n->node_type, 0)) return 1;
    for (int i = 0; i < n->child_count; i++)
        if (program_uses_lanes(n->children[i])) return 1;
    return 0;
}

/* One message's C: its struct, the release of the fields it owns, its
 * registry entry (the id its sends and its receive arms use) and its
 * --emit-header entry. generate_program emits every message this way
 * ahead of the actors and functions, as it does the structs, so the order
 * of the merged program does not matter: an actor generated before a
 * message it handled had no id for it, so the arm was dropped, and an
 * imported message, which the merge puts before main, could not be
 * handled by the program's own actors at all (#3341). */
static void emit_message_definition(CodeGenerator* gen, ASTNode* child) {
    // Generate optimized message struct with field packing
    if (child && child->value) {
        int field_count = 0;
        for (int i = 0; i < child->child_count; i++) {
            if (child->children[i] && child->children[i]->type == AST_MESSAGE_FIELD) {
                field_count++;
            }
        }
        
        print_line(gen, "// Message: %s (%d fields)", child->value, field_count);
        
        // Natural alignment only (#2509). Messages with more than
        // four fields used to be declared aligned(64), but a
        // payload lives in a malloc'd copy (aether_send_message),
        // which promises 16 bytes, and the receiver reads it
        // through a pointer of this type: undefined behaviour,
        // and aligned vector moves the compiler may pick for it
        // fault. One reader per copy, so the cache line bought
        // nothing, and it padded every such message to 64 bytes.
        print_line(gen, "typedef struct %s {", child->value);
        indent(gen);
        // The field order and types are the ones the embedding
        // header gets (#2517).
        emit_message_struct_body(gen->program, child, gen->output, gen->indent_level);

        MessageFieldDef* first_field = NULL;
        MessageFieldDef* last_field = NULL;

        // Build field list for registry. We store the resolved
        // C type for each field so downstream codegen (receive
        // destructuring, struct-literal send-side) can emit the
        // correct type without re-deriving it from type_kind,
        // which loses information for composite types like
        // `string[]` (element type) and structs (struct name).
        for (int i = 0; i < child->child_count; i++) {
            ASTNode* field = child->children[i];
            if (field && field->type == AST_MESSAGE_FIELD) {
                MessageFieldDef* field_def = (MessageFieldDef*)malloc(sizeof(MessageFieldDef));
                field_def->name = strdup(field->value);
                field_def->type_kind = field->node_type ? field->node_type->kind : TYPE_UNKNOWN;
                field_def->c_type = NULL;
                field_def->owned = tc_type_is_owned(field->node_type);   /* #3142 */
                if (field->node_type) {
                    const char* resolved = get_c_type(field->node_type);
                    if (resolved) {
                        field_def->c_type = strdup(resolved);
                    }
                }
                field_def->next = NULL;

                if (!first_field) {
                    first_field = field_def;
                    last_field = field_def;
                } else {
                    last_field->next = field_def;
                    last_field = field_def;
                }
            }
        }
        unindent(gen);
        print_line(gen, "} %s;", child->value);
        print_line(gen, "");
        /* The death notice the runtime writes (#2974): this
         * struct must be its AetherDownMsg. */
        if (child->annotation && strcmp(child->annotation, "system") == 0 &&
            strcmp(child->value, "Down") == 0) {
            print_line(gen, "#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L");
            print_line(gen, "_Static_assert(sizeof(Down) == sizeof(AetherDownMsg) &&");
            print_line(gen, "               offsetof(Down, ref) == offsetof(AetherDownMsg, ref) &&");
            print_line(gen, "               offsetof(Down, reason) == offsetof(AetherDownMsg, reason),");
            print_line(gen, "               \"Down must be the runtime's AetherDownMsg\");");
            print_line(gen, "#endif");
            print_line(gen, "");
        }

        /* Per-message heap-string-field release function
         * (#466). Walked by the receive-handler dispatch
         * before `aether_free_message` so the deep-
         * copied AetherString allocations the sender
         * stamped in (codegen_expr.c send-side) are
         * reclaimed when the recipient is done with the
         * message. No-op for messages with no string
         * fields; the codegen_actor.c dispatch skips
         * the call in that case via
         * `message_has_string_field`. */
        if (message_owns_fields(gen, child->value)) {
            /* Forward-declare `string_release` here so the
             * generated release_fields function compiles
             * even on tests that don't `import std.string`
             * (and therefore don't get the extern
             * registry's prototype). The duplicate-but-
             * matching declaration is tolerated by C —
             * matches the registry's
             * `void string_release(const char*)` exactly
             * when std.string IS imported. */
            print_line(gen, "extern void string_release(const char*);");
            print_line(gen, "static inline void _aether_msg_release_%s(%s* m) {",
                       child->value, child->value);
            indent(gen);
            print_line(gen, "if (!m) return;");
            /* Each field the message owns: a string the sender
             * copied, a closure or struct it took (#2525, #2921). */
            for (int fi = 0; fi < child->child_count; fi++) {
                ASTNode* f = child->children[fi];
                if (f && f->type == AST_MESSAGE_FIELD && own_part_owns(gen, f->node_type))
                    own_emit_part(gen, f->node_type, cg_internf("m->%s", f->value), OWN_DROP);
                /* #3142: an owned pointer the handler did not take
                 * (its binding empties the field), or a message
                 * that was never handled. */
                else if (f && f->type == AST_MESSAGE_FIELD)
                    emit_owned_ptr_drop(gen, f->node_type, cg_internf("m->%s", f->value));
                /* #3847: a box its send made that no handler took. */
                int slot = f && f->type == AST_MESSAGE_FIELD ? message_box_slot(child, f->value) : -1;
                if (slot >= 0)
                    print_line(gen, "if (m->_ae_boxed[%d] & 0x%xu) { m->_ae_boxed[%d] &= (unsigned char)~0x%xu; "
                                    "_aether_release_closure(m->%s); m->%s = NULL; }",
                               slot / 8, 1u << (slot % 8), slot / 8, 1u << (slot % 8), f->value, f->value);
            }
            unindent(gen);
            print_line(gen, "}");
            print_line(gen, "");
        }

        /* #4018: the message as a value: its struct's copy, drop, store
         * and move, over this typedef, when the program holds it as one. */
        for (int vi = 0; message_value_used(child->value) && vi < gen->program->child_count; vi++) {
            ASTNode* vs = gen->program->children[vi];
            if (ast_is_message_value_struct(vs) && vs->value && strcmp(vs->value, child->value) == 0) {
                generate_message_value_struct_ops(gen, vs);
                break;
            }
        }

        // Generate type-specific memory pool for this message type
        print_line(gen, "// Type-specific memory pool for %s", child->value);
        print_line(gen, "// DECLARE_TYPE_POOL(%s)", child->value);
        print_line(gen, "// DECLARE_TLS_POOL(%s)", child->value);
        print_line(gen, "");

        register_message_type(gen->message_registry, child->value, first_field);

        // The --emit-header file; #996 had gated this on the
        // --emit=csrc catalog header, which left it empty (#2517).
        if (gen->header_file) {
            emit_message_to_header(gen, child);
        }
    }
}

/* #3524: the helpers integer division and remainder, and a float converted
 * to an integer type, go through (emit_int_edge_op and emit_float_to_int in
 * codegen_expr.c), with Java's rules:
 *  - a zero divisor panics with `where`, which names the category
 *    `division_by_zero` and the operation's source position;
 *  - the most negative value divided by -1 is itself (the negation wraps,
 *    computed in unsigned), and its remainder 0;
 *  - a float saturates at the type's range, and NaN is 0.
 * Plain C99 with no builtin, so every compiler and target takes them: GCC,
 * Clang, cl.exe, emcc and the ESP32 toolchain. A constant divisor other than
 * 0 and -1, or a float constant, never reaches them. */
static void emit_int_edge_helpers(CodeGenerator* gen) {
    /* A signed integer against an unsigned one, by value (emit_mixed_sign_
     * compare, codegen_expr.c): -1, 0 or 1 as s is below, at or above u. */
    fprintf(gen->output,
        "static inline AETHER_MAYBE_UNUSED int _ae_cmp_su(int64_t s, uint64_t u) {\n"
        "    if (s < 0) return -1;\n"
        "    return (uint64_t)s < u ? -1 : (uint64_t)s > u ? 1 : 0;\n"
        "}\n");
    fprintf(gen->output,
        "#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)\n"
        "static inline AETHER_MAYBE_UNUSED int _ae_shift_add_i32(int x, int y, unsigned k) {\n"
        "    return (int32_t)((uint32_t)((int64_t)y - x) + ((uint32_t)x << k));\n"
        "}\n"
        "#else\n"
        "#define _ae_shift_add_i32(x,y,k) (((x) * (int)((1u << (k)) - 1u)) + (y))\n"
        "#endif\n"
        "static inline AETHER_MAYBE_UNUSED int _ae_serial_mod_i32(int x, int d, int64_t m, unsigned k) {\n"
        "#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)\n"
        "    int64_t q = ((int64_t)x * m) >> k;\n"
        "    int64_t y = (int64_t)x - ((x >> 31) & d);\n"
        "    return (int)(y - q * d);\n"
        "#else\n"
        "    (void)m; (void)k; return x %% d;\n"
        "#endif\n"
        "}\n");
    static const struct { const char* sfx; const char* t; const char* ut; int is_signed; } d[] = {
        { "i32", "int", "unsigned int", 1 },
        { "u32", "uint32_t", "uint32_t", 0 },
        { "i64", "int64_t", "uint64_t", 1 },
        { "u64", "uint64_t", "uint64_t", 0 },
    };
    for (size_t i = 0; i < sizeof(d) / sizeof(d[0]); i++) {
        fprintf(gen->output,
                "static inline AETHER_MAYBE_UNUSED %s _ae_div_%s(%s a, %s b, const char* where) {\n"
                "    if (b == 0) aether_panic(where);\n",
                d[i].t, d[i].sfx, d[i].t, d[i].t);
        if (d[i].is_signed)
            fprintf(gen->output, "    return b == -1 ? (%s)((%s)0 - (%s)a) : a / b;\n}\n",
                    d[i].t, d[i].ut, d[i].ut);
        else
            fprintf(gen->output, "    return a / b;\n}\n");
        fprintf(gen->output,
                "static inline AETHER_MAYBE_UNUSED %s _ae_mod_%s(%s a, %s b, const char* where) {\n"
                "    if (b == 0) aether_panic(where);\n"
                "    return %s;\n}\n",
                d[i].t, d[i].sfx, d[i].t, d[i].t, d[i].is_signed ? "b == -1 ? 0 : a % b" : "a % b");
    }
    /* The bounds are exact doubles: `v >= hi` reaches the maximum, where a
     * 64-bit one (2^63, 2^64) is one past it. */
    print_line(gen, "#define _AE_F2I(name, src, dst, lo, lo_v, hi, hi_v) \\");
    print_line(gen, "    static inline AETHER_MAYBE_UNUSED dst name(src v) { \\");
    print_line(gen, "        return v != v ? (dst)0 : v <= (lo) ? (dst)(lo_v) : v >= (hi) ? (dst)(hi_v) : (dst)v; }");
    static const struct { const char* sfx; const char* t; const char* lo; const char* lo_v;
                          const char* hi; const char* hi_v; } f[] = {
        { "i8",  "int8_t",   "-128.0", "-128", "127.0", "127" },
        { "i16", "int16_t",  "-32768.0", "-32768", "32767.0", "32767" },
        { "i32", "int",      "-2147483648.0", "(-2147483647 - 1)", "2147483647.0", "2147483647" },
        { "i64", "int64_t",  "-9223372036854775808.0", "INT64_MIN", "9223372036854775808.0", "INT64_MAX" },
        { "u8",  "uint8_t",  "0.0", "0", "255.0", "255" },
        { "u16", "uint16_t", "0.0", "0", "65535.0", "65535" },
        { "u32", "uint32_t", "0.0", "0", "4294967295.0", "4294967295u" },
        { "u64", "uint64_t", "0.0", "0", "18446744073709551616.0", "UINT64_MAX" },
    };
    for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        fprintf(gen->output, "_AE_F2I(_ae_f2%s, double, %s, %s, %s, %s, %s)\n",
                f[i].sfx, f[i].t, f[i].lo, f[i].lo_v, f[i].hi, f[i].hi_v);
        fprintf(gen->output, "_AE_F2I(_ae_ld2%s, long double, %s, %s, %s, %s, %s)\n",
                f[i].sfx, f[i].t, f[i].lo, f[i].lo_v, f[i].hi, f[i].hi_v);
    }
}


/* #3839: does an extern name one of the lane block's helpers? They are all
 * `_ae_`-prefixed (std.lanes binds them by @extern), and no other extern a
 * module declares is, so the prefix is the test: a program whose only lane
 * use is `lanes.native8()` or `lanes.cpu_has_avx2()`, which hold no lane
 * type, still gets the block its call names. */
static int extern_names_lane_helper(const ASTNode* ext) {
    if (!ext || ext->type != AST_EXTERN_FUNCTION) return 0;
    const char* sym = extern_c_symbol(ext);
    if (!sym) sym = ext->value;
    return sym && strncmp(sym, "_ae_", 4) == 0;
}

/* #3839: does the program need the lane block (the vector types, the
 * std.lanes helpers and <emmintrin.h>)? Yes when anything in it has a lane
 * type, when an extern of the program or of a module it loaded names a lane
 * helper, and when a module is imported at a target (#2607), whose region
 * emits the eight-lane block again. A program with none of these, hello
 * among them, compiled about 4,200 lines of them for nothing (hello's
 * preprocessed C went from 8,783 to 4,548 lines without them). */
static int program_needs_lane_block(ASTNode* program) {
    if (program_uses_lanes(program)) return 1;
    for (int i = 0; i < program->child_count; i++)
        if (extern_names_lane_helper(program->children[i])) return 1;
    if (!global_module_registry) return 0;
    for (int m = 0; m < global_module_registry->module_count; m++) {
        AetherModule* mod = global_module_registry->modules[m];
        if (!mod) continue;
        if (mod->lane_target) return 1;
        for (int i = 0; mod->ast && i < mod->ast->child_count; i++)
            if (extern_names_lane_helper(mod->ast->children[i])) return 1;
    }
    return 0;
}

/* The lane block: emitted only for a program that needs it
 * (program_needs_lane_block, #3839). */
static void emit_lane_block(CodeGenerator* gen, ASTNode* program) {
    /* #2146: vector lanes. The GCC/Clang vector extensions are the whole
       implementation — lane-wise `+ - * /`, `v[i]`, a comparison yielding an
       all-ones/zero mask per lane, and a vector `?:` that selects per lane.
       A compiler without them cannot express the type at all, so the header
       says so rather than silently compiling something slower or wrong.
       The helpers are `static inline` in this TU, so `lanes.min(a, b)` is a
       single instruction after inlining, not a call. */
    print_line(gen, "#if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#  define AETHER_HAS_LANES 1");
    print_line(gen, "typedef float  AeF32x4 __attribute__((vector_size(16)));");
    print_line(gen, "typedef double AeF64x2 __attribute__((vector_size(16)));");
    print_line(gen, "typedef int32_t AeI32x4 __attribute__((vector_size(16)));");
    print_line(gen, "typedef int64_t AeI64x2 __attribute__((vector_size(16)));");
    print_line(gen, "typedef int16_t AeI16x8 __attribute__((vector_size(16)));");
    print_line(gen, "typedef uint32_t AeU32x4 __attribute__((vector_size(16)));");
    print_line(gen, "typedef uint16_t AeU16x8 __attribute__((vector_size(16)));");   /* #3524: i16x8's left shift */
    /* #2428: eight lanes, 32 bytes. With AVX2 an f32x8 is one 256-bit
       register and each operation one instruction. Without it the type is
       a struct of two four-lane halves. A plain 32-byte vector would compile
       there too, but a target with no 32-byte registers (SSE, NEON) has no
       machine mode for it: GCC keeps every such value in memory and splits
       only the arithmetic, so a loop paid a load and a store per value per
       iteration and ran 25% behind the same loop on f32x4, and a 32-byte
       comparison it did not split at all (a comiss and cmov per lane, 9x
       behind). Two halves live in two registers and cost exactly two f32x4
       operations. Every f32x8 / i32x8 operation goes through an _ae_f32x8_*
       / _ae_i32x8_* helper, codegen routes the operators there, so the
       source is the same either way and the build flag picks the form:
       `-mavx2` or `-march=native` through aether.toml's [build] cflags.
       The two forms are different C types, so C compiled separately that
       exchanges these by value must use the same -m flags as the program.
       The native type is declared 16-byte aligned, the alignment heap
       storage guarantees: at its natural 32, GCC moved through calloc'd
       slices and malloc'd closure environments with vmovaps, which faults
       when the block is only 16-aligned (glibc, macOS). Not where a 256-bit
       local cannot be compiled (AETHER_AVX_STACK_UNSAFE, #3023). */
    print_line(gen, "#if defined(__AVX2__) && !AETHER_AVX_STACK_UNSAFE");
    print_line(gen, "#  define AETHER_LANES8_NATIVE 1");
    print_line(gen, "#else");
    print_line(gen, "#  define AETHER_LANES8_NATIVE 0");
    print_line(gen, "#endif");
    /* SSE2 intrinsics for the saturating packs (_mm_packs_epi32 /
       _mm_packus_epi16). Only needed on x86 with SSE2; elsewhere the packs use
       a scalar fallback and this header is not referenced. */
    print_line(gen, "#if defined(__SSE2__)");
    print_line(gen, "#  include <emmintrin.h>");
    print_line(gen, "#endif");
    print_line(gen, "#else");
    print_line(gen, "#  define AETHER_HAS_LANES 0");
    print_line(gen, "#endif");
    /* #2799: a program that uses a lane type, compiled by a C compiler
       without the vector extensions (cl.exe), says so in one line rather
       than in a cascade of syntax errors at the first AeF32x4. */
    if (program_uses_lanes(program)) {
        print_line(gen, "#if !AETHER_HAS_LANES");
        print_line(gen, "#error \"this program uses lane types (std.lanes: f32x4 and the rest), "
                        "which are the vector extensions of GCC and Clang; build it with one of them\"");
        print_line(gen, "#endif");
    }
    print_line(gen, "#if AETHER_HAS_LANES");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_splat(float v) { return (AeF32x4){v, v, v, v}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_set(float a, float b, float c, float d) { return (AeF32x4){a, b, c, d}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_load(void* p, int64_t i) { AeF32x4 v; memcpy(&v, (char*)p + (size_t)i * 4u, 16); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_f32x4_store(void* p, int64_t i, AeF32x4 v) { memcpy((char*)p + (size_t)i * 4u, &v, 16); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x4_lane(AeF32x4 v, int64_t i) { return v[i & 3]; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x4_sum(AeF32x4 v) { return v[0] + v[1] + v[2] + v[3]; }");
    /* select is the bit-blend, not a vector `?:`: GCC accepts the ternary on
       vectors in C++ only, so in C the mask does the work — the lane is
       all-ones where the comparison held, so (m & a) | (~m & b) is the lane
       from a or from b, and -O2 folds it back to a blend instruction. The
       union is the documented GCC/Clang way to view the same register as
       floats and as integers. */
    print_line(gen, "typedef union { AeF32x4 f; AeI32x4 i; } _AeF32x4Bits;");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_select(AeI32x4 m, AeF32x4 a, AeF32x4 b) { _AeF32x4Bits av, bv, rv; av.f = a; bv.f = b; rv.i = (m & av.i) | (~m & bv.i); return rv.f; }");
    /* #3815: min and max are `a < b ? a : b` and `a > b ? a : b` per lane.
       On x86 that is exactly what MINPS(a, b) and MAXPS(a, b) compute, NaN
       and signed zeros included: either returns its second operand when a
       lane of either is NaN or both are zero. GCC and Clang emit the compare
       and the blend for the select, never the one instruction, which put
       both on a running minimum's loop-carried chain. Elsewhere the select
       stays: AArch64's fmin returns the NaN and fminnm the number, neither
       of which is this rule. */
    print_line(gen, "#if defined(__SSE__)");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_min(AeF32x4 a, AeF32x4 b) { return __builtin_ia32_minps(a, b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_max(AeF32x4 a, AeF32x4 b) { return __builtin_ia32_maxps(a, b); }");
    print_line(gen, "#else");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_min(AeF32x4 a, AeF32x4 b) { return _ae_f32x4_select(a < b, a, b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_max(AeF32x4 a, AeF32x4 b) { return _ae_f32x4_select(a > b, a, b); }");
    print_line(gen, "#endif");
    /* #2158: a lane square root and absolute value. Both are EXACT — IEEE
       square root is correctly rounded, and clearing the sign bit is not an
       approximation — so the lane form changes no result. It replaces four
       extracts, four scalar calls and a rebuild with the one instruction the
       hardware has had since SSE2 (sqrtps / andps; vsqrt / bic on NEON).

       Three spellings, because there is no one portable one. Clang has the
       elementwise builtin. GCC does not, and its four-element loop only
       becomes sqrtps under -fno-math-errno — a flag that changes what the
       rest of the program's libm calls promise, so it is not ours to assume;
       on x86 it takes the SSE2 builtin directly instead. Anywhere else the
       loop stands: still correct, just scalar. */
    print_line(gen, "#if defined(__clang__) && defined(__has_builtin)");
    print_line(gen, "#  if __has_builtin(__builtin_elementwise_sqrt)");
    print_line(gen, "#    define AETHER_LANE_ELEMENTWISE 1");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    print_line(gen, "#ifndef AETHER_LANE_ELEMENTWISE");
    print_line(gen, "#  define AETHER_LANE_ELEMENTWISE 0");
    print_line(gen, "#endif");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_sqrt(AeF32x4 v) {");
    print_line(gen, "#if AETHER_LANE_ELEMENTWISE");
    print_line(gen, "    return __builtin_elementwise_sqrt(v);");
    print_line(gen, "#elif defined(__SSE2__)");
    print_line(gen, "    return (AeF32x4)__builtin_ia32_sqrtps(v);");
    print_line(gen, "#else");
    print_line(gen, "    AeF32x4 r; for (int i = 0; i < 4; i++) r[i] = __builtin_sqrtf(v[i]); return r;");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_abs(AeF32x4 v) { _AeF32x4Bits b, r; b.f = v; AeI32x4 m = {0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff}; r.i = b.i & m; return r.f; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_lt(AeF32x4 a, AeF32x4 b) { return a < b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_le(AeF32x4 a, AeF32x4 b) { return a <= b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_gt(AeF32x4 a, AeF32x4 b) { return a > b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_ge(AeF32x4 a, AeF32x4 b) { return a >= b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_eq(AeF32x4 a, AeF32x4 b) { return a == b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_and(AeI32x4 a, AeI32x4 b) { return a & b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_or(AeI32x4 a, AeI32x4 b) { return a | b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_not(AeI32x4 a) { return ~a; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i32x4_any(AeI32x4 m) { return (m[0] | m[1] | m[2] | m[3]) != 0; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i32x4_all(AeI32x4 m) { return m[0] != 0 && m[1] != 0 && m[2] != 0 && m[3] != 0; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i32x4_lane(AeI32x4 v, int64_t i) { return v[i & 3]; }");
    /* #2550: moves between lanes. A shuffle with constant lane numbers is
       one instruction on every target (unpcklps / movlhps / shufps on SSE,
       zip / ext on NEON); GCC spells it __builtin_shuffle with a mask
       vector, Clang __builtin_shufflevector with the numbers. Lanes 0-3 are
       `a`'s and 4-7 `b`'s. _AE_SHUFFLE8 serves the native eight-lane forms
       in emit_lanes8_block. */
    print_line(gen, "#if defined(__clang__)");
    print_line(gen, "#  define _AE_SHUFFLE4(a, b, i, j, k, l) __builtin_shufflevector((a), (b), i, j, k, l)");
    print_line(gen, "#  define _AE_SHUFFLE8(a, b, i0, i1, i2, i3, i4, i5, i6, i7) __builtin_shufflevector((a), (b), i0, i1, i2, i3, i4, i5, i6, i7)");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_SHUFFLE4(a, b, i, j, k, l) __builtin_shuffle((a), (b), (AeI32x4){i, j, k, l})");
    print_line(gen, "#  define _AE_SHUFFLE8(a, b, i0, i1, i2, i3, i4, i5, i6, i7) __builtin_shuffle((a), (b), (AeI32x8){i0, i1, i2, i3, i4, i5, i6, i7})");
    print_line(gen, "#endif");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_unpacklo(AeF32x4 a, AeF32x4 b) { return _AE_SHUFFLE4(a, b, 0, 4, 1, 5); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_unpackhi(AeF32x4 a, AeF32x4 b) { return _AE_SHUFFLE4(a, b, 2, 6, 3, 7); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_pairs_lo(AeF32x4 a, AeF32x4 b) { return _AE_SHUFFLE4(a, b, 0, 1, 4, 5); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_pairs_hi(AeF32x4 a, AeF32x4 b) { return _AE_SHUFFLE4(a, b, 2, 3, 6, 7); }");
    /* #2603: the four lanes' bits as integers and back. A vector cast between
       two types of one size reinterprets the register (no conversion), the
       documented GCC/Clang spelling of _mm_castps_si128. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_f32x4_bits(AeF32x4 v) { return (AeI32x4)v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF32x4 _ae_f32x4_from_bits(AeI32x4 v) { return (AeF32x4)v; }");
    /* #2603: the smallest / largest lane, compared in one fixed order (lanes
       0 and 2, 1 and 3, then the two winners) with min4's rule, `a < b ? a :
       b`, so a NaN or a tie gives the same lane on every instruction set. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x4_reduce_min(AeF32x4 v) { float a = v[0] < v[2] ? v[0] : v[2]; float b = v[1] < v[3] ? v[1] : v[3]; return a < b ? a : b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED float _ae_f32x4_reduce_max(AeF32x4 v) { float a = v[0] > v[2] ? v[0] : v[2]; float b = v[1] > v[3] ? v[1] : v[3]; return a > b ? a : b; }");
    /* #2607: whether this CPU runs AVX2 code (and its OS saves the 256-bit
       registers), for choosing a module imported at `@target("avx2")`.
       0 off x86, where no such copy can run. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_cpu_avx2(void) {");
    print_line(gen, "#if defined(__x86_64__) || defined(__i386__)");
    print_line(gen, "    __builtin_cpu_init(); return __builtin_cpu_supports(\"avx2\") ? 1 : 0;");
    print_line(gen, "#else");
    print_line(gen, "    return 0;");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_splat(double v) { return (AeF64x2){v, v}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_set(double a, double b) { return (AeF64x2){a, b}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_load(void* p, int64_t i) { AeF64x2 v; memcpy(&v, (char*)p + (size_t)i * 8u, 16); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_f64x2_store(void* p, int64_t i, AeF64x2 v) { memcpy((char*)p + (size_t)i * 8u, &v, 16); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED double _ae_f64x2_lane(AeF64x2 v, int64_t i) { return v[i & 1]; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED double _ae_f64x2_sum(AeF64x2 v) { return v[0] + v[1]; }");
    print_line(gen, "typedef union { AeF64x2 f; AeI64x2 i; } _AeF64x2Bits;");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_blend(AeI64x2 m, AeF64x2 a, AeF64x2 b) { _AeF64x2Bits av, bv, rv; av.f = a; bv.f = b; rv.i = (m & av.i) | (~m & bv.i); return rv.f; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_min(AeF64x2 a, AeF64x2 b) { return _ae_f64x2_blend(a < b, a, b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_max(AeF64x2 a, AeF64x2 b) { return _ae_f64x2_blend(a > b, a, b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_select(AeI64x2 m, AeF64x2 a, AeF64x2 b) { return _ae_f64x2_blend(m, a, b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_sqrt(AeF64x2 v) {");
    print_line(gen, "#if AETHER_LANE_ELEMENTWISE");
    print_line(gen, "    return __builtin_elementwise_sqrt(v);");
    print_line(gen, "#elif defined(__SSE2__)");
    print_line(gen, "    return (AeF64x2)__builtin_ia32_sqrtpd(v);");
    print_line(gen, "#else");
    print_line(gen, "    AeF64x2 r; for (int i = 0; i < 2; i++) r[i] = __builtin_sqrt(v[i]); return r;");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeF64x2 _ae_f64x2_abs(AeF64x2 v) { _AeF64x2Bits b, r; b.f = v; AeI64x2 m = {0x7fffffffffffffffLL, 0x7fffffffffffffffLL}; r.i = b.i & m; return r.f; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_f64x2_lt(AeF64x2 a, AeF64x2 b) { return a < b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_f64x2_le(AeF64x2 a, AeF64x2 b) { return a <= b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_f64x2_gt(AeF64x2 a, AeF64x2 b) { return a > b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_f64x2_ge(AeF64x2 a, AeF64x2 b) { return a >= b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_f64x2_eq(AeF64x2 a, AeF64x2 b) { return a == b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_i64x2_and(AeI64x2 a, AeI64x2 b) { return a & b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_i64x2_or(AeI64x2 a, AeI64x2 b) { return a | b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI64x2 _ae_i64x2_not(AeI64x2 a) { return ~a; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i64x2_any(AeI64x2 m) { return (m[0] | m[1]) != 0; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_i64x2_all(AeI64x2 m) { return m[0] != 0 && m[1] != 0; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i64x2_lane(AeI64x2 v, int64_t i) { return v[i & 1]; }");
    /* #2212: integer lanes for image/audio kernels (JPEG IDCT, YCbCr->RGB,
       PNG filters, mixing). vector_size arithmetic lowers to SSE2/NEON at
       -O2; the only ops without a portable operator are the two saturating
       packs, which take the hardware instruction where there is one and a
       clamped scalar loop otherwise. Lanes are read/written as int (a 16-bit
       lane widens to int in Aether). */
    /* i32x4: four 32-bit lanes, in their own right (not just a mask). */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_splat(int v) { return (AeI32x4){v, v, v, v}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_set(int a, int b, int c, int d) { return (AeI32x4){a, b, c, d}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_load(void* p, int64_t i) { AeI32x4 v; memcpy(&v, (char*)p + (size_t)i * 4u, 16); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_i32x4_store(void* p, int64_t i, AeI32x4 v) { memcpy((char*)p + (size_t)i * 4u, &v, 16); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_add(AeI32x4 a, AeI32x4 b) { return a + b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_sub(AeI32x4 a, AeI32x4 b) { return a - b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_mul(AeI32x4 a, AeI32x4 b) { return a * b; }");
    /* Shifts by a compile-time-or-runtime constant count; the count is the
       same for every lane (a vector-scalar shift), which is what the hardware
       shift-immediate/GPR-count forms provide. #3524: the count is masked to
       the lane's width (& 31 here, & 15 for 16-bit lanes), as a scalar
       shift's is, where C leaves a count of the width or more undefined
       (x86 gives 0, a scalar shift on ARM64 masks), and a left shift runs
       in unsigned, so a bit shifted into the sign is defined. Inlined, a
       constant count inside the width folds the mask away: the plain
       shift-immediate instruction. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_shl(AeI32x4 a, int64_t n) { AeU32x4 u; memcpy(&u, &a, 16); u = u << (uint32_t)(n & 31); AeI32x4 r; memcpy(&r, &u, 16); return r; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_shr(AeI32x4 a, int64_t n) { return a >> (int32_t)(n & 31); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_shr_u(AeI32x4 a, int64_t n) { AeU32x4 u; memcpy(&u, &a, 16); u = u >> (uint32_t)(n & 31); AeI32x4 r; memcpy(&r, &u, 16); return r; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_min(AeI32x4 a, AeI32x4 b) { AeI32x4 m = a < b; return (m & a) | (~m & b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI32x4 _ae_i32x4_max(AeI32x4 a, AeI32x4 b) { AeI32x4 m = a > b; return (m & a) | (~m & b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i32x4_sum(AeI32x4 v) { return (int64_t)v[0] + v[1] + v[2] + v[3]; }");
    /* i16x8: eight 16-bit lanes. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_splat(int v) { return (AeI16x8){(int16_t)v, (int16_t)v, (int16_t)v, (int16_t)v, (int16_t)v, (int16_t)v, (int16_t)v, (int16_t)v}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_set(int a, int b, int c, int d, int e, int f, int g, int h) { return (AeI16x8){(int16_t)a, (int16_t)b, (int16_t)c, (int16_t)d, (int16_t)e, (int16_t)f, (int16_t)g, (int16_t)h}; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_load(void* p, int64_t i) { AeI16x8 v; memcpy(&v, (char*)p + (size_t)i * 2u, 16); return v; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_i16x8_store(void* p, int64_t i, AeI16x8 v) { memcpy((char*)p + (size_t)i * 2u, &v, 16); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t _ae_i16x8_lane(AeI16x8 v, int64_t i) { return v[i & 7]; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_add(AeI16x8 a, AeI16x8 b) { return a + b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_sub(AeI16x8 a, AeI16x8 b) { return a - b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_mul(AeI16x8 a, AeI16x8 b) { return a * b; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_shl(AeI16x8 a, int64_t n) { AeU16x8 u; memcpy(&u, &a, 16); u = u << (uint16_t)(n & 15); AeI16x8 r; memcpy(&r, &u, 16); return r; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_shr(AeI16x8 a, int64_t n) { return a >> (int16_t)(n & 15); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_min(AeI16x8 a, AeI16x8 b) { AeI16x8 m = a < b; return (m & a) | (~m & b); }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i16x8_max(AeI16x8 a, AeI16x8 b) { AeI16x8 m = a > b; return (m & a) | (~m & b); }");
    emit_lane_int_div_helpers(gen);
    /* Saturating packs. i32x4 -> i16x8 packs two i32x4 vectors (a in the low
       four lanes, b in the high four) with signed saturation; i16x8 -> u8x16
       packs two i16x8 with unsigned saturation to bytes. These are the JPEG
       decoder's hot exit. SSE2 has the exact instruction; elsewhere a clamped
       scalar loop is correct, just not one instruction. u8x16 is returned in
       an AeI16x8-shaped 16-byte register the caller stores as bytes. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AeI16x8 _ae_i32x4_packs_i16x8(AeI32x4 a, AeI32x4 b) {");
    print_line(gen, "#if defined(__SSE2__)");
    print_line(gen, "    AeI16x8 r; __m128i p = _mm_packs_epi32((__m128i)a, (__m128i)b); memcpy(&r, &p, 16); return r;");
    print_line(gen, "#else");
    print_line(gen, "    AeI16x8 r; for (int i = 0; i < 4; i++) { int32_t x = a[i]; r[i] = (int16_t)(x < -32768 ? -32768 : x > 32767 ? 32767 : x); }");
    print_line(gen, "    for (int i = 0; i < 4; i++) { int32_t x = b[i]; r[i + 4] = (int16_t)(x < -32768 ? -32768 : x > 32767 ? 32767 : x); } return r;");
    print_line(gen, "#endif");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _ae_i16x8_packus_u8x16(AeI16x8 a, AeI16x8 b, void* out) {");
    print_line(gen, "#if defined(__SSE2__)");
    print_line(gen, "    __m128i p = _mm_packus_epi16((__m128i)a, (__m128i)b); memcpy(out, &p, 16);");
    print_line(gen, "#else");
    print_line(gen, "    unsigned char* o = (unsigned char*)out;");
    print_line(gen, "    for (int i = 0; i < 8; i++) { int16_t x = a[i]; o[i] = (unsigned char)(x < 0 ? 0 : x > 255 ? 255 : x); }");
    print_line(gen, "    for (int i = 0; i < 8; i++) { int16_t x = b[i]; o[i + 8] = (unsigned char)(x < 0 ? 0 : x > 255 ? 255 : x); }");
    print_line(gen, "#endif");
    print_line(gen, "}");
    emit_lanes8_block(gen);
    print_line(gen, "#endif /* AETHER_HAS_LANES */");
}

void generate_program(CodeGenerator* gen, ASTNode* program) {
    if (!program || program->type != AST_PROGRAM) return;
    gen->program = program;

    /* Link requirements from the resolved import graph — the very first line
     * of the TU (a // comment is inert to the preprocessor, so it may precede
     * the MinGW #if below). */
    emit_link_requirements(gen, program);
    emit_source_requirements(gen, program);
    emit_c_include_dirs(gen, program);
    emit_module_build_flags(gen, program);
    emit_source_flags(gen, program);
    emit_entry_point(gen, program);
    // #2292: the entry program's constants get a reserved C name, before any
    // other pass reads or rewrites the names.
    rename_entry_constants(program);
    // #976: rewrite C-keyword value identifiers to a valid C spelling before
    // any codegen pass reads their names (must run before escape analysis and
    // emission, which both key off the identifier names).
    mangle_keyword_value_idents(program);
    mangle_libc_named_globals(program);
    note_written_c_names(program);
    rename_leading_underscore_functions(program);
    rename_extern_colliding_functions(program);
    /* #2683: after the function renames, so a call's name is the one its
     * C spelling is made from. */
    rename_locals_shadowing_functions(program);
    /* And a local named like a type or function the C declares by that name. */
    rename_locals_shadowing_types(program);
    /* #2746, #2994: before any pass keys an exit free or a store off a
     * local's name. */
    rename_scoped_bindings(program);
    /* The rename changed definition names, which are the index's keys,
       without changing the child count it is keyed on. */
    program_index_reset();
    /* So are the hoisting answers the checker kept (#3083). */
    hoist_cache_reset();
    erase_string_retype_casts(program);
    /* #2586: the functions used as fn-pointer values, by name, before any
     * pass classifies a function or emits a return of one. */
    discover_fn_values(gen);
    // Note: `gen->program` is the source of truth for the
    // structural-escape-analysis lookup (issue #405). Setting it
    // here means every per-fn codegen pass beyond this point can
    // recognise user-defined `-> string` functions as heap-returning.

    // If emitting header, write prologue
    if (gen->emit_header && gen->header_file) {
        emit_header_prologue(gen, NULL);
    }

    // MinGW (native Windows): bind printf / vsnprintf / snprintf to the
    // C99-conformant __mingw_* family instead of the legacy MSVCRT ones.
    // Without this, on MINGW64 the MSVCRT implementations mishandle the
    // C99 conversions Aether emits (%lld / %llu / %zu / %g) AND
    // vsnprintf(NULL, 0, ...) returns -1 rather than the would-be length.
    // The latter breaks the two-pass sizing in _aether_interp below
    // (malloc(-1+1) → a 0-byte buffer, then nothing written) — i.e. empty
    // string interpolation, which is exactly issue #681. This must be set
    // before any system header is pulled in, so it is the first thing in
    // the generated translation unit. Compiles to nothing off MinGW.
    print_line(gen, "#if defined(__MINGW32__) && !defined(__USE_MINGW_ANSI_STDIO)");
    print_line(gen, "#define __USE_MINGW_ANSI_STDIO 1");
    print_line(gen, "#endif");
    // #4092: each float operation is rounded on its own. ae compiles with
    // -ffp-contract=off (tools/ae_internal.h); this pins it for Clang, and
    // MSVC, in a build that compiles the generated C without ae's flags.
    // GCC has no such pragma, so there the flag is what pins it.
    print_line(gen, "#if defined(__clang__)");
    print_line(gen, "#pragma STDC FP_CONTRACT OFF");
    print_line(gen, "#elif defined(_MSC_VER)");
    print_line(gen, "#pragma fp_contract(off)");
    print_line(gen, "#endif");

    // Generate includes for runtime libraries
    print_line(gen, "#include <stdio.h>");
    print_line(gen, "#include <stdlib.h>");
    print_line(gen, "#include <string.h>");
    print_line(gen, "#include <stdbool.h>");
    print_line(gen, "#include <stdatomic.h>");
    print_line(gen, "#include <stdint.h>");
    print_line(gen, "#include <time.h>");
    print_line(gen, "#include <setjmp.h>");
    /* #2799: the POSIX scalar types an Aether type may be spelled as
       (`ssize_t`, `pid_t`, `mode_t`, c_abi_alias_kind) are no part of
       cl.exe's C library: `ssize_t neg(void);` was C2061. Its own spellings,
       for the values its functions take (getpid gives an int). */
    print_line(gen, "#if defined(_MSC_VER)");
    print_line(gen, "#  ifndef _SSIZE_T_DEFINED");
    print_line(gen, "#    define _SSIZE_T_DEFINED");
    print_line(gen, "typedef intptr_t ssize_t;");
    print_line(gen, "#  endif");
    print_line(gen, "#  ifndef _AE_PID_T_DEFINED");
    print_line(gen, "#    define _AE_PID_T_DEFINED");
    print_line(gen, "typedef int pid_t;");
    print_line(gen, "typedef unsigned short mode_t;");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    emit_libc_extern_headers(gen, program);
    print_line(gen, "#include \"aether_panic.h\"");
    /* #2956: a `try` that catches an interruption (a library call's deadline
     * or cancel) re-raises it after its own cleanup. */
    print_line(gen, "extern int  aether_exec_interrupting(void);");
    print_line(gen, "extern void aether_exec_reraise(void);");
    /* Imported wrappers and trailing-underscore privates are emitted with
       internal linkage, so a translation unit that imports a module and calls
       only part of it has unused statics left over. Downstream builds with
       -Wall -Werror would fail on generated code they did not write, so the
       storage class carries the attribute rather than the consumer carrying a
       -Wno flag. The allocation helpers below carry it too (#3425): clang
       warns of an unused static inline function in a .c file, gcc does not. */
    print_line(gen, "#ifndef AETHER_MAYBE_UNUSED");
    print_line(gen, "#  if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#    define AETHER_MAYBE_UNUSED __attribute__((unused))");
    print_line(gen, "#  else");
    print_line(gen, "#    define AETHER_MAYBE_UNUSED");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* #3849: an `@inline` function, inlined at every call site whatever the
       optimisation level (GCC and Clang honour always_inline at -O0 too);
       a compiler with neither form gets C99 `inline`, a hint. */
    /* #4187: a recursive function's body is a static function of its own
     * when the C is optimised (fn_own_body_split). Unoptimised it gains
     * nothing, and a debugger's breakpoint on the function's name would stop
     * in the symbol that calls the body: there the two are one function. */
    print_line(gen, "#ifdef __OPTIMIZE__");
    print_line(gen, "#    define AETHER_OWN_BODIES 1");
    print_line(gen, "#    define AETHER_OWN_BODY static");
    print_line(gen, "#else");
    print_line(gen, "#    define AETHER_OWN_BODY");
    print_line(gen, "#endif");
    print_line(gen, "#ifndef AETHER_ALWAYS_INLINE");
    print_line(gen, "#  if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#    define AETHER_ALWAYS_INLINE inline __attribute__((always_inline))");
    print_line(gen, "#  elif defined(_MSC_VER)");
    print_line(gen, "#    define AETHER_ALWAYS_INLINE __forceinline");
    print_line(gen, "#  else");
    print_line(gen, "#    define AETHER_ALWAYS_INLINE inline");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* #3377: every allocation the generated code makes for itself (a
     * captured variable's cell, a ref, a closure's environment or box, a
     * thunk, heap.new) goes through _aether_alloc. Out of memory, it ends a
     * library call with AETHER_OUT_OF_MEMORY and is a panic naming what ran
     * out elsewhere (aether_out_of_memory); the result used to be used
     * unchecked, a NULL dereference. A malloc the program calls itself keeps
     * returning NULL (_aether_alloc_or_null) and ends a library call at its
     * next safe point. The flag and the refusal are the runtime's test hook
     * (aether_test_fail_alloc_after): one load while no test armed it. The
     * names are parenthesized where the helpers are defined, so a test can
     * wrap the call sites in a macro of the same name (closure_local_env_free
     * counts closure environments and cells that way).
     *
     * #3455: a library's references to the runtime's data are weak on ELF
     * and Mach-O, as its callback registry's is (below): a library linked
     * with its runtime left to the host (a raw `cc -shared`, a gateway
     * script) binds a function at its first call, but a datum when it is
     * loaded, so with the flags strong it did not load at all where no
     * runtime was yet (`ae lib-info`). A flag that is absent reads as
     * unarmed. A PE DLL is always fully linked, and a weak reference does
     * not bind to a DLL import, so there they stay strong (Cygwin's and
     * MSYS2's gcc make PE too, and define no _WIN32: a weak flag read as
     * absent there would have left a shared-runtime library's loops
     * unpolled); so do they in an executable, which links its runtime.
     * Loaded before any runtime with lazy binding, such a library now runs
     * with the flags absent, so without deadline polls, where it would not
     * have loaded at all: a load order no host Aether makes uses. */
    if (gen->emit_lib) {
        print_line(gen, "#if !defined(_WIN32) && !defined(__CYGWIN__) && (defined(__GNUC__) || defined(__clang__))");
        print_line(gen, "#define AETHER_RT_DATA __attribute__((weak))");
        print_line(gen, "#define AETHER_RT_DATA_PRESENT(s) (&(s) != 0)");
        print_line(gen, "#endif");
    }
    print_line(gen, "#ifndef AETHER_RT_DATA");
    print_line(gen, "#define AETHER_RT_DATA");
    print_line(gen, "#define AETHER_RT_DATA_PRESENT(s) 1");
    print_line(gen, "#endif");
    print_line(gen, "extern _Atomic int aether_alloc_test_armed AETHER_RT_DATA;");
    print_line(gen, "extern int  aether_alloc_test_refuses(void);");
    print_line(gen, "extern void aether_alloc_failed(int why);");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void* (_aether_alloc)(size_t size, int zeroed, const char* what) {");
    print_line(gen, "    void* p = (AETHER_RT_DATA_PRESENT(aether_alloc_test_armed) &&");
    print_line(gen, "               atomic_load_explicit(&aether_alloc_test_armed, memory_order_relaxed) &&");
    print_line(gen, "               aether_alloc_test_refuses()) ? (void*)0 : zeroed ? calloc(1, size) : malloc(size);");
    print_line(gen, "    if (!p) aether_out_of_memory(what);");
    print_line(gen, "    return p;");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void* (_aether_alloc_or_null)(size_t size) {");
    print_line(gen, "    void* p = (AETHER_RT_DATA_PRESENT(aether_alloc_test_armed) &&");
    print_line(gen, "               atomic_load_explicit(&aether_alloc_test_armed, memory_order_relaxed) &&");
    print_line(gen, "               aether_alloc_test_refuses()) ? (void*)0 : calloc(1, size);");
    print_line(gen, "    if (!p) aether_alloc_failed(5);  /* AETHER_STOP_OUT_OF_MEMORY */");
    print_line(gen, "    return p;");
    print_line(gen, "}");
    print_line(gen, "#include \"aether_slice.h\"");   /* #1286 `T[]` fat pointer */
    /* Cons-cell sequence type — std.collections.string_seq.
     *
     * We include the header unconditionally rather than gating on
     * "program uses *StringSeq" because:
     *   1. Detecting use requires walking every type annotation in
     *      the AST, including transitively-imported externs.
     *   2. The header is small (one struct + 10 prototypes, only
     *      <stddef.h> transitively) so the cost of including it
     *      always is negligible.
     *   3. The full struct definition is required at the call site
     *      whenever a `match` arm pattern-matches `[h|t]` against a
     *      *StringSeq, because the lowered C reads `s->head` /
     *      `s->tail` directly. A forward decl wouldn't be enough.
     *   4. The runtime header path is wired via tools/ae.c's -I
     *      flags (-I.../std/collections), and libaether.a (or the
     *      from-source fallback build) provides the symbols.
     */
    print_line(gen, "#include \"aether_stringseq.h\"");
    /* #1986: the headers modules in the closure asked for, before anything
     * this file declares, so a `static inline` they carry is what the calls
     * to it resolve to. */
    emit_c_include_directives(gen, program);
    gen->own_deadlines = strmap_has(&program_index(program)->externs, "aether_limit_begin");
    /* Issue #343 codegen tripwire: when --emit=lib is set, the loop
     * codegen emits a check at every loop head that calls
     * aether_caps_deadline_tripped() / __aether_abort_call(). The
     * symbols live in runtime/aether_resource_caps.{h,c}, which the
     * --emit=lib build links via libaether.a; declare the prototypes
     * inline so the emitted .c compiles cleanly without pulling
     * runtime headers into user-program path. Zero cost on
     * --emit=exe builds — the gate elides both the extern decls and
     * the per-loop checks. */
    if (gen->emit_lib) {
        /* aether_caps_armed is a global, nonzero once any thread has armed
         * (or tripped) a deadline or cancelled a call. Testing it first keeps
         * the loop-head check to one load when no deadline is in use: the
         * call and its two thread-local reads were ~22% of mquickjs-ae's run
         * time on macOS, where each TLS read goes through _tlv_get_addr. An
         * atomic, loaded relaxed (a plain load on x86 and ARM), so a loop
         * sees a cancel another thread makes while it runs (#2956): as a
         * plain int, clang loaded it once before a loop that calls nothing. */
        print_line(gen, "extern _Atomic int aether_caps_armed AETHER_RT_DATA;   /* weak: see _aether_alloc */");
        print_line(gen, "extern int  aether_caps_deadline_tripped(void);");
        print_line(gen, "extern void __aether_abort_call(void);");
        /* #2956: the safe point. Inside an execution a passed deadline or a
         * cancel ends it (runtime/aether_exec.h); outside one the loop
         * breaks as before. */
        print_line(gen, "extern int  aether_exec_poll(void);");
    } else if (gen->own_deadlines) {
        print_line(gen, "extern _Atomic int aether_caps_armed;");
        print_line(gen, "extern void aether_limit_poll(void);");
    }
    print_line(gen, "#ifdef _WIN32");
    /* The program TU does not include <windows.h> (#2673): mingw-w64's
     * winnt.h brings <x86intrin.h> and every AVX-512 and AVX10 header with
     * it, some 80,000 lines that were most of the time a build spent
     * compiling the program. The few Windows services it needs (console
     * setup, the monotonic clock, the preemption yield, an actor's own
     * thread) are runtime functions, and the actor runtime's headers give it
     * the thread types alone (AETHER_THREAD_TYPES_ONLY). A header a module
     * asks for with @c_include, emitted above, can still bring windows.h in,
     * so these limit what it declares: nothing from USER or GDI. That drops
     * winuser.h and wingdi.h, a third of the names windows.h puts in the TU,
     * among them ACCEL, MSG and every CreateWindow / SendMessage / GetObject
     * A-or-W macro, which a program's own function could otherwise be
     * renamed into (#2292). The words it still defines as macros are
     * undefined after the last include; see emit_windows_macro_undefs. */
    print_line(gen, "#define AETHER_THREAD_TYPES_ONLY 1");
    print_line(gen, "#ifndef WIN32_LEAN_AND_MEAN");
    print_line(gen, "#define WIN32_LEAN_AND_MEAN");
    print_line(gen, "#endif");
    print_line(gen, "#define NOUSER");
    print_line(gen, "#define NOGDI");
    print_line(gen, "#define NOMINMAX");
    print_line(gen, "#elif defined(__EMSCRIPTEN__)");
    print_line(gen, "#include <emscripten.h>");
    print_line(gen, "#else");
    print_line(gen, "#include <unistd.h>");
    print_line(gen, "#include <sched.h>");
    print_line(gen, "#endif");
    print_line(gen, "#ifndef likely");
    print_line(gen, "#  if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#    define likely(x)   __builtin_expect(!!(x), 1)");
    print_line(gen, "#    define unlikely(x) __builtin_expect(!!(x), 0)");
    print_line(gen, "#  else");
    print_line(gen, "#    define likely(x)   (x)");
    print_line(gen, "#    define unlikely(x) (x)");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* --stack-check: one comparison at a function's entry, against this
     * unit's copy of the thread's limit (0 until it is asked for). A static
     * copy, not the runtime's variable: Windows cannot import a
     * thread-local from the shared runtime. */
    if (gen->stack_check) {
        print_line(gen, "#if (defined(__GNUC__) || defined(__clang__)) && !defined(__wasm__)");
        print_line(gen, "static AETHER_TLS_SHARED uintptr_t _aether_stack_inv;");
        print_line(gen, "#define AETHER_STACK_CHECK(fn) do { \\");
        print_line(gen, "    if (__builtin_expect((uintptr_t)__builtin_frame_address(0) < ~_aether_stack_inv, 0) && \\");
        print_line(gen, "        aether_stack_exhausted(&_aether_stack_inv)) aether_panic(\"stack exhausted in \" fn); } while (0)");
        print_line(gen, "#else");
        print_line(gen, "#define AETHER_STACK_CHECK(fn) ((void)0)");
        print_line(gen, "#endif");
    }
    /* --null-check. Out of line and cold, so a check is a test and a branch
     * never taken, and one the C compiler has proved is gone. */
    if (gen->null_check) {
        print_line(gen, "#if defined(__GNUC__) || defined(__clang__)");
        print_line(gen, "#  define AETHER_NULL_COLD __attribute__((noreturn, cold, noinline, unused))");
        print_line(gen, "#else");
        print_line(gen, "#  define AETHER_NULL_COLD");
        print_line(gen, "#endif");
        print_line(gen, "static AETHER_NULL_COLD void _aether_null_reached(const char* why) { aether_panic(why); }");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED void* _aether_nn(const void* p, const char* why) {");
        print_line(gen, "    if (unlikely(!p)) _aether_null_reached(why);");
        print_line(gen, "    return (void*)(uintptr_t)p;");
        print_line(gen, "}");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED AetherSlice _aether_nn_view(AetherSlice s, const char* why) {");
        print_line(gen, "    if (unlikely(!s.ptr) && s.len == AETHER_SLICE_UNBOUNDED) _aether_null_reached(why);");
        print_line(gen, "    return s;");
        print_line(gen, "}");
        print_line(gen, "#define AETHER_NN(p, why) ((void)_aether_nn((const void*)(p), why), (p))");
    }
    // Cooperative preemption: reduction counter for loop yield points
    if (gen->preempt_loops) {
        print_line(gen, "static int _aether_reductions = 10000;");
        print_line(gen, "#ifdef _WIN32");
        print_line(gen, "void aether_thread_yield(void);   /* SwitchToThread, in the runtime (#2673) */");
        print_line(gen, "#define sched_yield() aether_thread_yield()");
        print_line(gen, "#elif defined(__EMSCRIPTEN__)");
        print_line(gen, "#define sched_yield() ((void)0)");
        print_line(gen, "#endif");
    }
    /* GCC/Clang vs MSVC: guards for statement expressions ({...}) and computed goto */
    /* AETHER_MAYBE_UNUSED is defined above, before the first helper that
     * carries it. */
    /* #3142: `move x` of an owned pointer: its value, and the place left
     * holding nothing, so the release at the place's exit skips it. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void* aether_owned_take(void** p) "
                    "{ void* v = *p; *p = NULL; return v; }");
    /* Weak linkage for a @c_callback DEFINITION: the symbol stays external (a C
       caller binds it by name), but if the module carrying it lands in more than
       one translation unit, the duplicate definitions dedupe at link instead of
       colliding with "multiple definition". No-op where weak is unsupported —
       there a single-TU build still links, and the multi-TU case was already
       impossible on that toolchain. PE cannot export a weak definition, so a
       Windows DLL `ae` links (one TU) is compiled with -DAETHER_WEAK_DEF=
       (empty: strong) for its @c_callbacks to be found by name (#2547). */
    print_line(gen, "#ifndef AETHER_WEAK_DEF");
    print_line(gen, "#  if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#    define AETHER_WEAK_DEF __attribute__((weak))");
    print_line(gen, "#  else");
    print_line(gen, "#    define AETHER_WEAK_DEF");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* #2937: a library function exported through its aether_<name> alias,
       out of the library's exported names (lib_fn_is_local). A DLL exports
       what it names, so PE needs nothing. */
    print_line(gen, "#ifndef AETHER_LIB_LOCAL");
    print_line(gen, "#  if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)");
    print_line(gen, "#    define AETHER_LIB_LOCAL __attribute__((visibility(\"hidden\")))");
    print_line(gen, "#  else");
    print_line(gen, "#    define AETHER_LIB_LOCAL");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* #3023: where the native eight-lane type cannot be compiled at all.
       It is a 32-byte vector declared 16-byte aligned (for heap storage, see
       AETHER_LANES8_NATIVE below), and GCC on Win64, which cannot realign
       the stack for it (GCC bug 54412), stops with an internal compiler
       error (expand_one_stack_var_1) on such a local when it is not
       optimizing and every local lives on the stack. That is any f32x8
       local in an AVX function, whether AVX comes from -mavx2 or from a
       @target("avx2") region. Optimized, GCC keeps the value in registers or
       addresses it unaligned; a naturally aligned 32-byte vector compiles
       either way, and Clang realigns the stack. There the eight-lane types
       take the two-halves form, whose 16-byte halves are naturally aligned,
       and a @target region is plain code: a debug build, so the speed is not
       the point. */
    print_line(gen, "#if defined(_WIN32) && defined(__GNUC__) && !defined(__clang__) && !defined(__OPTIMIZE__)");
    print_line(gen, "#  define AETHER_AVX_STACK_UNSAFE 1");
    print_line(gen, "#else");
    print_line(gen, "#  define AETHER_AVX_STACK_UNSAFE 0");
    print_line(gen, "#endif");
    if (program_needs_lane_block(program)) emit_lane_block(gen, program);
    print_line(gen, "#ifndef AETHER_GCC_COMPAT");
    print_line(gen, "#  if (defined(__GNUC__) || defined(__clang__)) && !defined(__EMSCRIPTEN__)");
    print_line(gen, "#    define AETHER_GCC_COMPAT 1");
    print_line(gen, "#  else");
    print_line(gen, "#    define AETHER_GCC_COMPAT 0");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* #2799: the bit counts and the byte copy generated code uses. GCC and
       Clang get their builtins as before; another compiler (cl.exe has none
       of them, and reported each as an undeclared function, C4013) gets
       memcpy and plain C that counts the same bits. A count of leading
       zeros of 0 is undefined for the builtins and 32 / 64 here. */
    /* A zeroed struct literal is `{}` for GCC and Clang and `{0}` in ISO C,
       and a struct with no fields gets one byte of its own there (ISO C has
       no struct without a member; cl.exe C2016). */
    print_line(gen, "#if AETHER_GCC_COMPAT");
    print_line(gen, "#  define _AE_ZERO_INIT");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_ZERO_INIT 0");
    print_line(gen, "#endif");
    /* A number literal divided by a zero literal, `1.0 / 0.0`, is IEEE
       infinity or NaN. GCC computes it; cl.exe refuses a constant division
       by zero (C2124), so another compiler gets the value by name. `s` is
       the zero's sign, 1 or -1: `1.0 / -0.0` is -infinity (#2799 review;
       the sign was dropped). Still a constant expression, for a static. */
    print_line(gen, "#if AETHER_GCC_COMPAT");
    print_line(gen, "#  define _AE_FDIV0(a, s) ((a) / ((s) * 0.0))");
    print_line(gen, "#else");
    print_line(gen, "#  include <math.h>");
    print_line(gen, "#  define _AE_FDIV0(a, s) ((a) * (s) > 0 ? (double)INFINITY : (a) * (s) < 0 ? -(double)INFINITY : (double)NAN)");
    print_line(gen, "#endif");
    /* A float `%` is the IEEE remainder of a truncated quotient, as Java's
       (the rules of #3524): C's fmod, the sign of the dividend, NaN for a
       zero divisor. C has no `%` on floating types, so `a % b` on doubles
       did not compile. The builtin needs no <math.h>, which the GCC path
       leaves out. */
    print_line(gen, "#if AETHER_GCC_COMPAT");
    print_line(gen, "#  define _AE_FMOD(a, b) __builtin_fmod((a), (b))");
    print_line(gen, "#  define _AE_FMODF(a, b) __builtin_fmodf((a), (b))");
    print_line(gen, "#  define _AE_FMODL(a, b) __builtin_fmodl((a), (b))");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_FMOD(a, b) fmod((a), (b))");
    print_line(gen, "#  define _AE_FMODF(a, b) fmodf((a), (b))");
    print_line(gen, "#  define _AE_FMODL(a, b) fmodl((a), (b))");
    print_line(gen, "#endif");
    print_line(gen, "#if AETHER_GCC_COMPAT");
    print_line(gen, "#  define _AE_MEMCPY(d, s, n) __builtin_memcpy((d), (s), (n))");
    print_line(gen, "#  define _AE_CLZ32(x) __builtin_clz(x)");
    print_line(gen, "#  define _AE_CLZ64(x) __builtin_clzll(x)");
    print_line(gen, "#  define _AE_POPCOUNT64(x) __builtin_popcountll(x)");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_MEMCPY(d, s, n) memcpy((d), (s), (n))");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_clz64(unsigned long long x) {");
    print_line(gen, "    int n = 0;");
    print_line(gen, "    if (!x) return 64;");
    print_line(gen, "    if (!(x >> 32)) { n += 32; x <<= 32; }");
    print_line(gen, "    if (!(x >> 48)) { n += 16; x <<= 16; }");
    print_line(gen, "    if (!(x >> 56)) { n += 8; x <<= 8; }");
    print_line(gen, "    if (!(x >> 60)) { n += 4; x <<= 4; }");
    print_line(gen, "    if (!(x >> 62)) { n += 2; x <<= 2; }");
    print_line(gen, "    if (!(x >> 63)) { n += 1; }");
    print_line(gen, "    return n;");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _ae_popcount64(unsigned long long x) {");
    print_line(gen, "    x = x - ((x >> 1) & 0x5555555555555555ULL);");
    print_line(gen, "    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);");
    print_line(gen, "    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;");
    print_line(gen, "    return (int)((x * 0x0101010101010101ULL) >> 56);");
    print_line(gen, "}");
    print_line(gen, "#  define _AE_CLZ32(x) (_ae_clz64((unsigned long long)(unsigned int)(x)) - 32)");
    print_line(gen, "#  define _AE_CLZ64(x) _ae_clz64((unsigned long long)(x))");
    print_line(gen, "#  define _AE_POPCOUNT64(x) _ae_popcount64((unsigned long long)(x))");
    print_line(gen, "#endif");
    emit_int_edge_helpers(gen);
    /* #2607: whether a module imported at @target("avx2") is compiled for
       AVX2: GCC or Clang building for x86. Anywhere else (another compiler,
       the AETHER_GCC_COMPAT=0 path, ARM, and GCC on Win64 without
       optimization, which cannot compile a 256-bit local, #3023) its region
       is plain code with no target attribute, the copy computes what the
       build's copy does, and lanes.native8() inside it says so. */
    print_line(gen, "#if AETHER_GCC_COMPAT && (defined(__x86_64__) || defined(__i386__)) && !AETHER_AVX_STACK_UNSAFE");
    print_line(gen, "#  define AETHER_LANE_TARGET_AVX2 1");
    print_line(gen, "#else");
    print_line(gen, "#  define AETHER_LANE_TARGET_AVX2 0");
    print_line(gen, "#endif");
    /* #2765: an operand evaluated ahead of the rest of its operation (#2478)
     * is held in a temporary of the type C gives it: inferred where the
     * compiler can (a statement expression with __auto_type), and declared
     * ahead of the statement with the operand's own type, in a comma
     * expression, where it cannot. */
    /* #4314: a platform `select()` of values that own something. */
    print_line(gen, "#ifndef _AE_ON_WINDOWS");
    print_line(gen, "#  ifdef _WIN32");
    print_line(gen, "#    define _AE_ON_WINDOWS 1");
    print_line(gen, "#    define _AE_ON_APPLE 0");
    print_line(gen, "#    define _AE_ON_OTHER 0");
    print_line(gen, "#  elif defined(__APPLE__)");
    print_line(gen, "#    define _AE_ON_WINDOWS 0");
    print_line(gen, "#    define _AE_ON_APPLE 1");
    print_line(gen, "#    define _AE_ON_OTHER 0");
    print_line(gen, "#  else");
    print_line(gen, "#    define _AE_ON_WINDOWS 0");
    print_line(gen, "#    define _AE_ON_APPLE 0");
    print_line(gen, "#    define _AE_ON_OTHER 1");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    print_line(gen, "#ifndef _AE_SEQ_OPEN");
    print_line(gen, "#  if AETHER_GCC_COMPAT");
    print_line(gen, "#    define _AE_SEQ_OPEN ({");
    print_line(gen, "#    define _AE_SEQ_LET(n) __auto_type n =");
    print_line(gen, "#    define _AE_SEQ_NEXT ;");
    print_line(gen, "#    define _AE_SEQ_CLOSE ; })");
    print_line(gen, "#    define _AE_C11_ONLY(d)");
    print_line(gen, "#    define _AE_AUTO(t) __auto_type");
    print_line(gen, "#  else");
    print_line(gen, "#    define _AE_SEQ_OPEN (");
    print_line(gen, "#    define _AE_SEQ_LET(n) n =");
    print_line(gen, "#    define _AE_SEQ_NEXT ,");
    print_line(gen, "#    define _AE_SEQ_CLOSE )");
    print_line(gen, "#    define _AE_C11_ONLY(d) d");
    print_line(gen, "#    define _AE_AUTO(t) t");
    print_line(gen, "#  endif");
    print_line(gen, "#endif");
    /* Suppress unused-function warnings for runtime helpers that may not
       be called in every program (clock_ns, interp, safe_str) */
    print_line(gen, "#if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#pragma GCC diagnostic push");
    print_line(gen, "#pragma GCC diagnostic ignored \"-Wunused-function\"");
    print_line(gen, "#endif");
    /* clock_ns helper — always available (used by timeout checks + clock_ns() builtin) */
    /* Windows: the runtime's monotonic clock, so the TU needs no
     * <windows.h> (#2673). The performance-counter read this replaced went
     * through a double, which drops nanoseconds once the counter is large. */
    print_line(gen, "#ifdef _WIN32");
    print_line(gen, "int64_t aether_clock_ns(void);");
    print_line(gen, "static inline int64_t _aether_clock_ns(void) { return aether_clock_ns(); }");
    print_line(gen, "#elif defined(__EMSCRIPTEN__)");
    print_line(gen, "static inline int64_t _aether_clock_ns(void) {");
    print_line(gen, "    return (int64_t)(emscripten_get_now() * 1000000.0);");
    print_line(gen, "}");
    print_line(gen, "#elif defined(__STDC_HOSTED__) && (__STDC_HOSTED__ == 0)");
    print_line(gen, "static inline int64_t _aether_clock_ns(void) { return 0; }");
    print_line(gen, "#else");
    print_line(gen, "static inline int64_t _aether_clock_ns(void) {");
    print_line(gen, "    struct timespec _ts;");
    print_line(gen, "    clock_gettime(CLOCK_MONOTONIC, &_ts);");
    print_line(gen, "    return (int64_t)_ts.tv_sec * 1000000000LL + _ts.tv_nsec;");
    print_line(gen, "}");
    print_line(gen, "#endif");
    /* The take of a string (R2): with `is_heap` the value is the taker's
     * already and passes as it is; otherwise a counted string is retained, a
     * pinned literal passes, and a C string is copied into a counted one,
     * its length read from the header where there is one. */
    print_line(gen, "#include <string.h>");
    print_line(gen, "#include <stdlib.h>");
    print_line(gen, "#include <stddef.h>");
    print_line(gen, "extern void* aether_caps_malloc(size_t bytes);");
    print_line(gen, "extern const char* string_new_with_length(void* data, size_t length);");
    print_line(gen, "extern void string_retain(const char*);");
    print_line(gen, "extern void aether_string_publish(const void*);");
    /* #3522: a module-level string `var`'s locked take and store. */
    print_line(gen, "extern const char* aether_string_var_take(const char* const* place, atomic_flag* lock);");
    print_line(gen, "extern void aether_string_var_store(const char** place, atomic_flag* lock, const char* v);");
    /* #3567: a header-defined struct's string field is given a recorded
     * reference, and characters C holds read back as the string they were
     * given from (std/string/aether_string.h). */
    print_line(gen, "extern const char* aether_string_give_c(const void* s);");
    print_line(gen, "extern const char* aether_string_from_c(const char* s);");
    /* #3567: a string stored into a `ptr` module var, recorded as
     * string.keep's reference is. */
    print_line(gen, "extern void* aether_string_keep_owned(const void* s);");
    /* The header of a counted string, as the runtime lays it out. A string
     * no other thread can reach is counted here, inline; a shared one
     * (#2919) is counted atomically by the runtime, which also frees the
     * last reference. Same rules as string_retain and string_release. */
    print_line(gen, "struct _AeStrHdr { %s };", AE_STR_FIELDS_TEXT(AETHER_STRING_FIELDS));
    /* A string's count, read where another thread may be changing it (a
     * shared string's count is atomic, runtime/utils/aether_count.h): an
     * atomic load, acquire, as aether_count_load is. A plain read of it
     * raced the other threads' changes. MSVC, which has no __atomic
     * builtins, gets a volatile read. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int aether_str_count_now(const int* p) {");
    print_line(gen, "#if defined(_MSC_VER) && !defined(__clang__)");
    print_line(gen, "    return *(const volatile int*)p;");
    print_line(gen, "#else");
    print_line(gen, "    return __atomic_load_n(p, __ATOMIC_ACQUIRE);");
    print_line(gen, "#endif");
    print_line(gen, "}");
    /* A take (R3): a counted string is retained (strings are immutable once
     * made) and a pinned one, a literal, handed over as it is; a plain C
     * string is the string a C place was given it from, retained, or else a
     * copy (aether_string_from_c, #3567), so a field read back and given
     * back returns the reference the field was given. The magic is read
     * byte by byte to stay ASan-clean on short literal allocations. */
    print_line(gen, "static inline const char* aether_uniform_heap_str(const char* s, int is_heap) {");
    print_line(gen, "    if (!s) return (const char*)0;");
    print_line(gen, "    if (is_heap) return s;");
    print_line(gen, "    const unsigned char* _p = (const unsigned char*)s;");
    print_line(gen, "    if (_p[0] == 0x%02X && _p[1] == 0x%02X && _p[2] == 0x%02X && _p[3] == 0x%02X) {",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "        struct _AeStrHdr* _h = (struct _AeStrHdr*)(void*)s;");
    print_line(gen, "        int _rc = aether_str_count_now(&_h->ref_count);");
    print_line(gen, "        if (_rc == 0x%X) return s;", (unsigned)AETHER_STRING_PINNED_REFS);
    print_line(gen, "        if (_rc & 0x%X) string_retain(s); else _h->ref_count = _rc + 1;",
               (unsigned)AETHER_STRING_SHARED_BIT);
    print_line(gen, "        return s;");
    print_line(gen, "    }");
    print_line(gen, "    return aether_string_from_c(s);");
    print_line(gen, "}");
    /* A string handed out as a `ptr` result: a pinned string (a literal, a
     * fault's name) is its C characters, as a literal used as a `ptr` is
     * wherever it goes; a counted string is the string itself, the
     * reference the return hands over. Read byte by byte, as above. */
    print_line(gen, "static inline void* aether_str_as_ptr_result(const char* s) {");
    print_line(gen, "    if (!s) return (void*)0;");
    print_line(gen, "    const unsigned char* _p = (const unsigned char*)s;");
    print_line(gen, "    if (_p[0] == 0x%02X && _p[1] == 0x%02X && _p[2] == 0x%02X && _p[3] == 0x%02X &&",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "        aether_str_count_now(&((const struct _AeStrHdr*)(const void*)s)->ref_count) == 0x%X)",
               (unsigned)AETHER_STRING_PINNED_REFS);
    print_line(gen, "        return (void*)((const struct _AeStrHdr*)(const void*)s)->data;");
    print_line(gen, "    return (void*)s;");
    print_line(gen, "}");
    /* #2586: ownership through a typed fn pointer, decided at run time. A
     * function used as a fn-pointer value that hands over owned strings
     * marks the one it returns (give, at its uniform-heap returns); a call
     * through a typed pointer clears the mark after its argument
     * temporaries and before the call (reset), and takes the result as owned
     * when it is the marked pointer, copying anything else (take): a C
     * function never marks, so C's string stays C's, and a string an Aether
     * function returns borrowed (a literal, its own parameter) is copied
     * before the call's temporaries are freed. The mark is the runtime's,
     * shared by every translation unit and reached only through calls
     * (aether_panic.h): on Windows a program linked against the shared
     * runtime cannot import a thread-local from the DLL (#2687). */
    print_line(gen, "static inline const char* aether_fnptr_give(const char* s) {");
    print_line(gen, "    aether_fnptr_mark((const void*)s);");
    print_line(gen, "    return s;");
    print_line(gen, "}");
    print_line(gen, "static inline void aether_fnptr_reset(void) { aether_fnptr_mark((const void*)0); }");
    print_line(gen, "static inline const char* aether_fnptr_take(const char* r) {");
    print_line(gen, "    return aether_uniform_heap_str(r, aether_fnptr_claim((const void*)r));");
    print_line(gen, "}");
    /* Release of the reference a place holds (aether_heap_str_free below).
     * Every string a place holds is a counted AetherString: a pinned one
     * is left alone, an unshared count above one is decremented in place,
     * and anything else goes through `string_release`. The magic header is
     * probed byte-by-byte with short-circuit (ASan-clean on 1-byte
     * allocations, the shape of aether_uniform_heap_str above).
     * string_release is forward-declared with the `const char*`
     * signature the extern-registry pass also uses, so the duplicate
     * declaration is tolerated by C. */
    print_line(gen, "extern void string_release(const char*);");
    /* #1301, #2923 allocation journal: while a panic frame is live, every
     * place that owns a string (a local, a temporary, a struct local) is
     * journaled by its address where it is declared, so aether_panic() runs
     * the releases a longjmp would skip on what each place holds then. A
     * release never touches the journal: a value may be held by several
     * places, and the journal knows places, not values. */
    print_line(gen, "typedef void (*AetherUnwindFree)(const void*);");
    print_line(gen, "extern int aether_unwind_track(const void*, AetherUnwindFree);");
    print_line(gen, "extern int aether_unwind_track_place(const void*, const void*, AetherUnwindFree);");
    print_line(gen, "extern int aether_unwind_track_owned_place(const void*, void (*)(void*));");
    print_line(gen, "extern void aether_unwind_forget(const void*);");
    /* #3787: a journal token, one per place the journal may name. 1: the
     * place was journaled, and its exit forgets it. 0: it was not, because
     * a defer's registration found no live frame, or a slice place's value
     * carries no count (a drain would have nothing to give back), and a
     * store may still journal that place. -1: a slice place's counted value
     * found no live frame, and the place is not asked again. The forget
     * runs only on 1. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void aether_unwind_forget_tok(int tok, const void* p) {");
    print_line(gen, "    if (tok > 0) aether_unwind_forget(p);");
    print_line(gen, "}");
    /* The slice's own mark says whether it holds a reference (R1, #3568):
     * a counted buffer's slices carry AETHER_SLICE_MADE, a counted string's
     * bytes AETHER_SLICE_STRING, and a view of memory no count covers
     * neither, so aether_slice_release gives back nothing for it. Such a
     * value is not journaled: the drain's release would do nothing. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int aether_slice_journal(const void* entry, AetherSlice v, AetherUnwindFree fn) {");
    print_line(gen, "    if (!(v.flags & (AETHER_SLICE_MADE | AETHER_SLICE_STRING))) return 0;");
    print_line(gen, "    return aether_unwind_track(entry, fn) ? 1 : -1;");
    print_line(gen, "}");
    /* A store into a slice place journaled by its mark: the place is
     * journaled when the value it is given is the first counted one. A
     * token of -1 was refused for want of a frame, and the frame depth a
     * place's stores run at is the one its declaration ran at (a store in a
     * `try` the declaration is outside keeps the place journaled from its
     * declaration, slice_place_journals_by_mark), so it is not asked again. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED AetherSlice aether_slice_set_journal(AetherSlice* p, AetherSlice v, int* tok, const void* entry, AetherUnwindFree fn) {");
    print_line(gen, "    aether_slice_release(p);");
    print_line(gen, "    if (!*tok) *tok = aether_slice_journal(entry, v, fn);");
    print_line(gen, "    return v;");
    print_line(gen, "}");
    print_line(gen, "extern void aether_teardown(void*);");
    /* Is `s` a counted AetherString, the one shape string_release frees?
     * The same byte-by-byte probe as aether_heap_str_free below. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int aether_str_is_counted(const char* s) {");
    print_line(gen, "    const unsigned char* _hp = (const unsigned char*)s;");
    print_line(gen, "    return s && _hp[0] == 0x%02X && _hp[1] == 0x%02X && _hp[2] == 0x%02X && _hp[3] == 0x%02X;",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "}");
    print_line(gen, "extern const char* aether_string_adopt(const char*);");
    print_line(gen, "static inline void aether_heap_str_free(const char* s) {");
    print_line(gen, "    if (!s) return;");
    print_line(gen, "    const unsigned char* _hp = (const unsigned char*)s;");
    print_line(gen, "    if (_hp[0] == 0x%02X && _hp[1] == 0x%02X && _hp[2] == 0x%02X && _hp[3] == 0x%02X) {",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "        struct _AeStrHdr* _h = (struct _AeStrHdr*)(void*)s;");
    print_line(gen, "        int _rc = aether_str_count_now(&_h->ref_count);");
    print_line(gen, "        if (_rc == 0x%X) return;", (unsigned)AETHER_STRING_PINNED_REFS);
    print_line(gen, "        if (!(_rc & 0x%X) && _rc > 1) { _h->ref_count = _rc - 1; return; }",
               (unsigned)AETHER_STRING_SHARED_BIT);
    print_line(gen, "        string_release(s);");
    print_line(gen, "    }");
    print_line(gen, "}");
    print_line(gen, "static void aether_unwind_free_str(const void* p) {");
    print_line(gen, "    aether_heap_str_free((const char*)p);");
    print_line(gen, "}");
    /* A string place (`owned` the address of its flag, or NULL when it owns
     * whatever it holds), journaled at the frame it is declared in: a panic
     * caught by a `try` inside that frame leaves it to the place (#2690). */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int aether_unwind_track_str_place(const void* place, const void* owned) {");
    print_line(gen, "    return aether_unwind_track_place(place, owned, aether_unwind_free_str);");
    print_line(gen, "}");
    /* Closure-env string capture: a closure env must OWN its captured
     * strings — the enclosing scope releases its own reference on
     * reassignment (loop-carried heap slots) and at scope exit, so a
     * borrowed pointer dangles by the time a STORED closure fires
     * (asks/closure-captured-heap-string-dangles.md). string_retain
     * no-ops on anything without the AetherString magic header
     * (literals, plain char*), so applying it to every read-only
     * string capture is safe. Forward-declared with the same
     * `const char*` signature the extern-registry pass uses (see
     * string_release above). Promoted (assigned-to) captures share a
     * heap cell instead and never come through here. The env's
     * reference is intentionally never released (closure envs have no
     * member-aware free today): a bounded leak per closure creation,
     * replacing a use-after-free. Residual: a PLAIN-malloc heap string
     * (magic-less, e.g. from an @heap extern) still can't be retained
     * — rare in capture position; noted in the ask. */
    print_line(gen, "extern void string_retain(const char*);");
    /* #1398: string_retain cannot take a reference to a magic-less pointer, so
       a plain malloc'd heap string was captured borrowed and freed by the
       enclosing scope while a stored closure still held it. The env now owns a
       real reference and gives it back in its generated teardown. */
    print_line(gen, "extern const char* aether_string_capture_owned(const char*);");
    print_line(gen, "extern void aether_string_release_captured(const char*);");
    print_line(gen, "static inline const char* aether_str_capture(const char* s) {");
    print_line(gen, "    return aether_string_capture_owned(s);");
    print_line(gen, "}");
    /* #2019: a captured variable a closure ASSIGNS to is promoted to a heap
     * cell that the declaring scope and every capturing env share. The cell
     * is reference-counted, so its lifetime is the union of theirs and no
     * one has to guess: the scope releases at exit, each env retains when
     * it is built and releases in its generated destructor, and the last
     * holder frees. The previous scheme freed the cell at scope exit only
     * when an escape walk could prove no env outlived the scope, and every
     * shape the walk could not see through (a callback passed inside a
     * tuple destructure, a closure handed to an extern that owns and frees
     * it) leaked one cell per call. The count is atomic, as the env count
     * is (#2494): an env that holds the cell can be released on a worker
     * thread while the declaring scope releases on its own. The union
     * keeps the cell's value aligned for any type. _aether_cell_last is the
     * one decrement every release shares, the generated struct cell
     * releases included. */
    print_line(gen, "typedef union { atomic_long _ae_refs; long double _ld; void* _p; long long _ll; } _AeCellHeader;");
    print_line(gen, "static inline void* _aether_cell_new(size_t size) {");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)_aether_alloc(sizeof(_AeCellHeader) + size, 1, \"out of memory allocating a captured variable\");");
    print_line(gen, "    atomic_init(&h->_ae_refs, 1);");
    print_line(gen, "    return (void*)(h + 1);");
    print_line(gen, "}");
    print_line(gen, "static inline void* _aether_cell_retain(void* cell) {");
    print_line(gen, "    if (cell) atomic_fetch_add_explicit(&((_AeCellHeader*)cell - 1)->_ae_refs, 1, memory_order_relaxed);");
    print_line(gen, "    return cell;");
    print_line(gen, "}");
    print_line(gen, "static inline int _aether_cell_last(_AeCellHeader* h) {");
    print_line(gen, "    return atomic_fetch_sub_explicit(&h->_ae_refs, 1, memory_order_acq_rel) == 1;");
    print_line(gen, "}");
    print_line(gen, "static inline void _aether_cell_release(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (_aether_cell_last(h)) free(h);");
    print_line(gen, "}");
    /* #3549, #3568: a slice cell holds one reference to the buffer it
     * holds, as every slice place does: a store into it gives back what it
     * held (aether_slice_set), and its last release gives back what it holds
     * then. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_cell_release_slice(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (!_aether_cell_last(h)) return;");
    print_line(gen, "    aether_slice_release((AetherSlice*)(void*)cell);");
    print_line(gen, "    free(h);");
    print_line(gen, "}");
    /* String-valued capture cell: the cell OWNS the heap string it holds, so
     * the last releaser frees that string before freeing the cell. Used for a
     * promoted capture whose C type is `const char*` — a closure that writes a
     * heap string through the shared cell (running-max / accumulator). Without
     * this the string the cell points at leaks once the (correct) suppression
     * of the closure-exit free lands; with a naive free-in-generic-release it
     * would instead free an int cell's bit pattern. `_aether_str_cell_set`
     * frees the previous value before storing a new one, so a per-iteration
     * reassignment does not leak the superseded string either. */
    /* Free a value held in a string cell ONLY if it is a refcounted
     * AetherString (magic header). A bare C literal ("" init, an interpolated
     * ${..} char*) or a plain malloc'd buffer is NOT owned by the cell and
     * must not be freed here — freeing a literal segfaults. This mirrors
     * aether_heap_str_free's magic check but omits its free()-the-rest branch,
     * because the cell only ever OWNS the magic-headed strings the codegen
     * routes through it (string_concat / copy / substring results); anything
     * else it merely points at. */
    print_line(gen, "static inline void _aether_str_cell_free_val(const char* s) {");
    print_line(gen, "    if (!s) return;");
    print_line(gen, "    const unsigned char* _hp = (const unsigned char*)s;");
    print_line(gen, "    if (_hp[0]==0x%02X && _hp[1]==0x%02X && _hp[2]==0x%02X && _hp[3]==0x%02X) {",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "        string_release(s);");
    print_line(gen, "    }");
    print_line(gen, "}");
    print_line(gen, "static inline void _aether_cell_release_str(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (_aether_cell_last(h)) { _aether_str_cell_free_val(*(const char**)cell); free(h); }");
    print_line(gen, "}");
    /* #2795: a `string?` cell owns the string it holds, as a string cell
     * does: every store gives it one of its own (emit_opt_cell_store), so
     * the last releaser gives that back. The struct is the layout of the
     * program's `ae_opt_string`, which is declared later. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_cell_release_optstr(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (!_aether_cell_last(h)) return;");
    print_line(gen, "    const struct { int has; const char* val; }* o = cell;");
    print_line(gen, "    if (o->has) _aether_str_cell_free_val(o->val);");
    print_line(gen, "    free(h);");
    print_line(gen, "}");
    /* #2797: a `ptr` cell a string is stored into (a closure's `x = s`)
     * holds the string's characters, the C string a `ptr` is, as a `ptr`
     * local bound to a plain string holds them. The cell keeps the string
     * those characters belong to in a second slot, a string of its own,
     * given back at the next string store or the cell's last release, so
     * the characters live as long as the variable, not as long as the
     * closure's environment the value came from. A store of any other
     * pointer writes the first slot alone. */
    print_line(gen, "extern const char* aether_string_data(const void* s);");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_ptr_cell_set_str(void** cell, const char* owned) {");
    print_line(gen, "    aether_string_publish(owned);");
    print_line(gen, "    const char* _old = ((const char**)cell)[1];");
    print_line(gen, "    ((const char**)cell)[1] = owned;");
    print_line(gen, "    cell[0] = owned ? (void*)aether_string_data(owned) : NULL;");
    print_line(gen, "    _aether_str_cell_free_val(_old);");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_cell_release_ptr(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (!_aether_cell_last(h)) return;");
    print_line(gen, "    _aether_str_cell_free_val(((const char**)cell)[1]);");
    print_line(gen, "    free(h);");
    print_line(gen, "}");
    /* #2618: a counted string stored carries a reference of its own (a take
     * never hands over a borrowed one; a literal is never freed), so the
     * value replaced is given back even when it is the same pointer:
     * `arr[0] = s` with `s` holding its own reference to the element's
     * string leaked one when the release was skipped. The slot is `volatile`
     * in an array a `try` writes, which a plain `const char**` would not
     * accept. */
    print_line(gen, "static inline void _aether_str_cell_set(const char* volatile* cell, const char* v) {");
    print_line(gen, "    const char* _old = *cell;");
    print_line(gen, "    *cell = v;");
    print_line(gen, "    _aether_str_cell_free_val(_old);");
    print_line(gen, "}");
    /* A cell a closure captured: the closure may run on another thread, so
     * the string is published before it is stored (#2919). */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_str_cell_set_shared(const char* volatile* cell, const char* v) {");
    print_line(gen, "    aether_string_publish(v);");
    print_line(gen, "    _aether_str_cell_set(cell, v);");
    print_line(gen, "}");
    /* #2618: an element a string array takes from another array (a
     * parameter's from its caller's, a whole-array copy, a closure's
     * capture): a counted string is shared, anything else copied, since a
     * plain buffer is its owner's to free. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED const char* _aether_str_elem_dup(const char* s) {");
    print_line(gen, "    if (!s) return s;");
    print_line(gen, "    if (aether_str_is_counted(s)) { string_retain(s); return s; }");
    print_line(gen, "    return aether_uniform_heap_str(s, 0);");
    print_line(gen, "}");
    /* #2765: every element of a `string[N]` field taken from another array
     * (emit_array_field_take), as a call, so a struct literal that fills
     * one is an expression. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_str_elems_take(const char** into, const char* const volatile* src, int n) {");
    print_line(gen, "    for (int _k = 0; _k < n; _k++) into[_k] = _aether_str_elem_dup(src[_k]);");
    print_line(gen, "}");
    /* #2723: a fixed-size array argument is a value its callee copies, and
     * one a `try` body writes has volatile elements, which the callee's
     * plain `E _param_a[N]` would not take. The call passes a copy instead,
     * read through a volatile pointer into an array of the call's own. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void* _aether_array_arg_copy(void* dst, const volatile void* src, size_t n) {");
    print_line(gen, "    unsigned char* _d = (unsigned char*)dst;");
    print_line(gen, "    const volatile unsigned char* _s = (const volatile unsigned char*)src;");
    print_line(gen, "    for (size_t _i = 0; _i < n; _i++) _d[_i] = _s[_i];");
    print_line(gen, "    return dst;");
    print_line(gen, "}");
    /* The value a string cell takes (emit_string_take_owned): what the take
     * left borrowed is copied, as for a return, and an owned PLAIN buffer
     * (an `@heap` extern's strdup, which the cell's release above would not
     * free) becomes a refcounted copy, the buffer freed. */
    print_line(gen, "static inline const char* _aether_str_cell_own(const char* s, int own) {");
    print_line(gen, "    if (!s || !own) return aether_uniform_heap_str(s, own);");
    print_line(gen, "    const unsigned char* _hp = (const unsigned char*)s;");
    print_line(gen, "    if (_hp[0]==0x%02X && _hp[1]==0x%02X && _hp[2]==0x%02X && _hp[3]==0x%02X) return s;",
               AE_STR_MAGIC_B0, AE_STR_MAGIC_B1, AE_STR_MAGIC_B2, AE_STR_MAGIC_B3);
    print_line(gen, "    const char* _c = aether_uniform_heap_str(s, 0);");
    print_line(gen, "    aether_heap_str_free(s);");
    print_line(gen, "    return _c;");
    print_line(gen, "}");
    /* Prototypes for the magic-aware string builtins the codegen emits
     * directly (char_at -> string_char_at, str_eq / match-on-string ->
     * string_equals). These are not routed through the normal extern-call
     * path, so their prototypes would otherwise be missing — an implicit-
     * declaration error under C99/-Werror. Declared unconditionally;
     * harmless if unused. */
    /* Signatures MUST match the extern-registry forms (emitted when
     * std.string is imported) verbatim, or C sees conflicting
     * declarations. */
    print_line(gen, "int string_char_at(const char*, int);");
    print_line(gen, "int string_equals(const char*, const char*);");
    /* string_compare too: <, <=, >, >= on strings compile to it (#2515). */
    print_line(gen, "int string_compare(const char*, const char*);");
    /* Codegen-internal: a `fn`-typed closure value stored into a list or
     * a map is boxed and routed here so the container holds its own
     * reference to the env and reclaims box + env when the element goes
     * (#2518). Not std.collections externs, so declare them directly. */
    print_line(gen, "int list_add_closure_owned(void*, void*);");
    print_line(gen, "int list_set_closure_owned(void*, int, void*);");
    print_line(gen, "int map_put_closure_owned(void*, const char*, void*);");
    /* String interpolation helper — portable, always available */
    print_line(gen, "#include <stdarg.h>");
    /* Returns the REFCOUNTED shape, not a bare buffer. Aether's `string` is
     * either, and the runtime cannot free a bare one: given a plain char* it
     * cannot tell a heap payload from a literal, so `string.free` no-ops and
     * the value leaks. Every interpolated string a caller freed by hand, or
     * handed to a helper that frees, leaked exactly that way (#1543).
     *
     * The runtime builds it as one inline allocation, header and payload
     * together (aether_interp_string). */
    /* #2521: the runtime's formatter, not vsnprintf: a `%s` segment is
     * written by its length, so a string value holding a NUL keeps the
     * bytes after it ("[${s}]" with s = "x\0y" is 5 bytes). The same
     * formatter prints an interpolation (print/println), where printf
     * stopped at the NUL too. */
    print_line(gen, "extern void* aether_interp_string(const char* fmt, va_list ap);");
    print_line(gen, "extern size_t aether_interp_format(char* out, size_t cap, FILE* f, const char* fmt, va_list ap);");
    print_line(gen, "extern size_t aether_write_bytes(FILE* f, const char* p, size_t n, int newline);");
    print_line(gen, "static void* _aether_interp(const char* fmt, ...) {");
    print_line(gen, "    va_list args;");
    print_line(gen, "    va_start(args, fmt);");
    print_line(gen, "    void* owned = aether_interp_string(fmt, args);");
    print_line(gen, "    va_end(args);");
    print_line(gen, "    return owned;");
    print_line(gen, "}");
    print_line(gen, "static int _aether_interp_print(const char* fmt, ...) {");
    print_line(gen, "    va_list args;");
    print_line(gen, "    va_start(args, fmt);");
    print_line(gen, "    size_t n = aether_interp_format((char*)0, 0, stdout, fmt, args);");
    print_line(gen, "    va_end(args);");
    print_line(gen, "    return (int)n;");
    print_line(gen, "}");
    /* NULL-safe string helper for print/println — avoids double-evaluating
     * the expression. Goes through aether_string_data() which dispatches
     * on the AetherString magic header so values returned by length-
     * bearing primitives (string_from_int, string_concat_wrapped,
     * fs.read_binary, …) print their payload bytes rather than the
     * struct header. Plain char* values pass through unchanged. */
    print_line(gen, "extern const char* aether_string_data(const void* s);");
    print_line(gen, "extern size_t aether_string_length(const void* s);");
    /* Issue #466: actor message heap-string deep-copy at send time.
     * `string_new_with_length` clones the source bytes into a fresh
     * refcounted AetherString. Exposed here so the message-send
     * codegen doesn't re-emit the prototype at every call site.
     * `string_release` is forward-declared with the extern-registry
     * pass's `const char*` signature above (next to the
     * aether_heap_str_free helper). Both that declaration and the
     * extern-registry / _aether_msg_release_<Msg> ones are identical, so
     * the duplicates are tolerated by C: no conflicting-types error.
     * string_new_with_length is declared as the std modules' extern is
     * (a `ptr` buffer, `-> string @heap`: `const char*` from `void*`, #3018,
     * #3030) for the same reason, with the runtime's size_t length: an
     * `int` filled only half of it (#3097), and an int64_t is not its type
     * where size_t is 32 bits (wasm32, ESP32), whose linker then traps the
     * call. */
    print_line(gen, "extern const char* string_new_with_length(void* data, size_t length);");
    /* A message's own string field, which the receiver releases (#466):
     * nothing the sender holds, so no other thread counts it. An `owned`
     * value is the sender's temporary. Held by nothing else (a counted
     * string whose count is 1, not pinned), it is the message's as it is:
     * a dying temporary moves (R3, #3535), and no thread but the receiver's
     * ever reaches it. Anything else is copied, and an owned temporary
     * freed once copied. An expression, so the ask that C without statement
     * expressions builds as one takes it the same way. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED const char* _aether_msg_str(const char* s, int owned) {");
    print_line(gen, "    if (!s) return s;");
    print_line(gen, "    if (owned && aether_str_is_counted(s)) {");
    print_line(gen, "        int _rc = aether_str_count_now(&((const struct _AeStrHdr*)(const void*)s)->ref_count);");
    print_line(gen, "        if (_rc != 0x%X && (_rc & 0x%X) == 1) return s;",
               (unsigned)AETHER_STRING_PINNED_REFS, (unsigned)AETHER_STRING_COUNT_MASK);
    print_line(gen, "    }");
    print_line(gen, "    const char* c = string_new_with_length((void*)aether_string_data(s), aether_string_length(s));");
    print_line(gen, "    if (owned) aether_heap_str_free(s);");
    print_line(gen, "    return c;");
    print_line(gen, "}");
    /* Issue #467: list / map heap-string-value owning-add helpers.
     * Prototypes emitted here so codegen can route `list.add(l,
     * heap_str)` / `map.put(m, k, heap_str)` calls to these symbols
     * even when the user's source doesn't `import std.list` /
     * `import std.collections` (the inline-extern shape some tests
     * use to declare just the raw functions). The stdlib archive
     * always contains the symbols.
     *
     * Parameter types match the extern-registry's pass exactly —
     * `void*` not `const void*` — so a duplicate decl from the
     * registry (when the source DOES import the module) doesn't
     * conflict. The header's `const void*` declaration is the
     * source-of-truth for consumers in C; the registry maps Aether's
     * `ptr` to `void*` without const, which is what this matches. */
    /* Adopting variants: the value is escaping into the container and
     * the caller's escape marking suppresses its own release, so the
     * container takes over that single reference without retaining.
     * The *_owned entries are the hand-callable ones that acquire
     * their own reference; routing codegen at them would leak a
     * refcount per add. */
    print_line(gen, "extern int list_add_string_adopted(void* list, void* item);");
    print_line(gen, "extern int list_set_string_adopted(void* list, int index, void* item);");
    print_line(gen, "extern int list_set_string_owned(void* list, int index, void* item);");
    print_line(gen, "extern int map_put_string_adopted(void* map, const char* key, void* value);");
    /* The adopting rewrite has to preserve `list.add` / `map.put`'s
     * string-return contract while calling an int-returning entry. Doing that
     * inline as `(adopted(...) ? "" : "...")` builds an expression whose value
     * every statement-position call then discards, and a discarded ternary is
     * -Wunused-value: `list.add(l, string.copy(p))` warned in ordinary user
     * code. A function call discards its result silently, so the conversion
     * lives in these helpers instead. */
    /* #2810, #2923: the container owns an adopted string from here. The
     * journal knows the place it came from, whose flag the move cleared, so
     * a panic after the adoption leaves it to the container. */
    /* The emitted store has already moved or retained its reference. Add
     * and put leave it with their caller on failure; release that reference
     * here before the next interruption poll can unwind the caller. Keep the
     * hand-callable runtime contracts (and list.set, which already consumes
     * its argument even on failure) unchanged. */
    print_line(gen, "static inline int _aether_list_add_take(void* list, void* item) {");
    print_line(gen, "    int ok = list_add_string_adopted(list, item);");
    print_line(gen, "    if (!ok) aether_heap_str_free((const char*)item);");
    print_line(gen, "    return ok;");
    print_line(gen, "}");
    print_line(gen, "static inline int _aether_map_put_take(void* map, const char* key, void* value) {");
    print_line(gen, "    int ok = map_put_string_adopted(map, key, value);");
    print_line(gen, "    if (!ok) aether_heap_str_free((const char*)value);");
    print_line(gen, "    return ok;");
    print_line(gen, "}");
    print_line(gen, "static inline const char* _aether_list_add_adopted(void* list, void* item) {");
    print_line(gen, "    return _aether_list_add_take(list, item) ? \"\" : \"list.add failed\";");
    print_line(gen, "}");
    print_line(gen, "static inline const char* _aether_map_put_adopted(void* map, const char* key, void* value) {");
    print_line(gen, "    return _aether_map_put_take(map, key, value) ? \"\" : \"map.put failed\";");
    print_line(gen, "}");
    /* #2497: the owning entries, for a value the container must hold its
     * own reference to (a struct field it only views: a refcounted string
     * is retained, a plain one copied). Same string-return contract. */
    print_line(gen, "extern int list_add_string_owned(void* list, void* item);");
    print_line(gen, "extern int map_put_string_owned(void* map, const char* key, void* value);");
    print_line(gen, "static inline const char* _aether_list_add_owned(void* list, void* item) {");
    print_line(gen, "    return list_add_string_owned(list, item) ? \"\" : \"list.add failed\";");
    print_line(gen, "}");
    print_line(gen, "static inline const char* _aether_map_put_owned(void* map, const char* key, void* value) {");
    print_line(gen, "    return map_put_string_owned(map, key, value) ? \"\" : \"map.put failed\";");
    print_line(gen, "}");
    print_line(gen, "static inline const char* _aether_list_add_closure(void* list, void* box) {");
    print_line(gen, "    return list_add_closure_owned(list, box) ? \"\" : \"list.add failed\";");
    print_line(gen, "}");
    print_line(gen, "static inline const char* _aether_map_put_closure(void* map, const char* key, void* box) {");
    print_line(gen, "    return map_put_closure_owned(map, key, box) ? \"\" : \"map.put failed\";");
    print_line(gen, "}");
    /* #3129: a null string is the empty text wherever it is read as text. */
    print_line(gen, "static inline const char* _aether_safe_str(const void* s) {");
    print_line(gen, "    if (!s) return \"\";");
    print_line(gen, "    return aether_string_data(s);");
    print_line(gen, "}");
    /* #3479: `s[i]` is the string's byte i as an int from 0 to 255, read
     * unsigned (a plain char is signed on some targets). Index `length` is
     * the terminator, 0, as a C-style scan (`while s[j] != 0`) reads it; one
     * below 0 or past it panics, as a slice index outside its length does:
     * it read past the string. */
    print_line(gen, "static inline int _aether_str_at(const void* s, int64_t i, const char* file, int line) {");
    print_line(gen, "    uint64_t n = s ? (uint64_t)aether_string_length(s) : 0;");
    print_line(gen, "    if ((uint64_t)i > n) aether_string_fail_index(i, n, file, line);");
    print_line(gen, "    if ((uint64_t)i == n) return 0;");
    print_line(gen, "    return (int)(unsigned char)_aether_safe_str(s)[i];");
    print_line(gen, "}");
    /* Owned-print helpers: a heap-producing CALL in bare print/println
     * argument position (`println(string.concat(a, b))`) is a temporary
     * nothing else owns; these print it and free it in one composable
     * expression. Bare identifiers never route here, their scope-exit
     * defer owns the free. */
    /* #2521: a string value is written by its length, so one holding a NUL
     * prints whole; printf's %s stopped at the NUL. A null string prints
     * nothing, as _aether_safe_str reads it (#3129). */
    print_line(gen, "extern size_t aether_print_string(FILE* f, const void* s, int newline);");
    print_line(gen, "static inline int _aether_print_str(const void* s) {");
    print_line(gen, "    return (int)aether_print_string(stdout, s, 0);");
    print_line(gen, "}");
    print_line(gen, "static inline int _aether_println_str(const void* s) {");
    print_line(gen, "    return (int)aether_print_string(stdout, s, 1);");
    print_line(gen, "}");
    /* #3526: a duration in an interpolation or a print is the formatter's %D
     * (aether_interp_format), written from the stack; the ring of eight
     * static buffers it was formatted into here was shared by every thread
     * and wrapped past eight durations in one interpolation. */
    // Built-in `sleep(ms)` lowers to aether_sleep_ms — a runtime helper
    // with a stable, prefixed name so user `extern sleep(...)` doesn't
    // conflict with libc's `unsigned int sleep(unsigned int)`. Issue #233.
    print_line(gen, "extern void aether_sleep_ms(int ms);");
    // Ref cells: heap-allocated mutable values for shared state in closures
    print_line(gen, "#if !AETHER_GCC_COMPAT");
    print_line(gen, "static void* _aether_ref_new(intptr_t val) { intptr_t* r = (intptr_t*)_aether_alloc(sizeof(intptr_t), 0, \"out of memory allocating a ref\"); *r = val; return (void*)r; }");
    print_line(gen, "#endif");
    /* #3622: the closure value (_AeClosure), the head every env starts with
     * (_AeEnvHead, _AE_ENV_HEAD_FIELDS) and the box with its tag
     * (_AeClosureBox, _AE_CLOSURE_TAG) come from the one header the runtime
     * builds closures from too (include/aether_closure.h, aether_closure_new),
     * so a closure made in C and one made here cannot be laid out apart. */
    print_line(gen, "#include \"aether_closure_abi.h\"");
    /* #3091: the function a call through a closure jumps to. The empty
     * closure (`null` in a closure slot, also when a `fn?` holds it) has
     * none, and the call panics with `where`, its category and source
     * position, instead of jumping to address 0. A call through a typed
     * function pointer an expression yields is checked here too (#3098). */
    print_line(gen, "typedef void (*_AeFnPtr)(void);");
    print_line(gen, "static inline _AeFnPtr _aether_callee_fn(_AeFnPtr fn, const char* where) {");
    print_line(gen, "    if (!fn) aether_panic(where);");
    print_line(gen, "    return fn;");
    print_line(gen, "}");
    /* The head every closure env starts with (_AeEnvHead, from
     * aether_closure_abi.h): its destructor (#1398) and its reference count
     * (#2494). An env is held by the closure value's owner and by every env
     * that captured the closure; each holder releases through the
     * destructor, which tears the env down on the last release. */
    print_line(gen, "static inline void _aether_closure_env_retain(void* e) { if (e) atomic_fetch_add_explicit(&((_AeEnvHead*)e)->_ae_refs, 1, memory_order_relaxed); }");
    /* #2765: every element of an `fn[N]` field taken from another array, a
     * reference to each env (emit_array_field_take), as a call. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_closure_elems_take(_AeClosure* into, const volatile _AeClosure* src, int n) {");
    print_line(gen, "    for (int _k = 0; _k < n; _k++) { into[_k] = src[_k]; _aether_closure_env_retain(into[_k].env); }");
    print_line(gen, "}");
    /* #2480: releases an env without knowing its closure, for a local bound
     * to more than one closure or to a call's result, and for a captured
     * closure (#2494). */
    print_line(gen, "static inline void _aether_closure_env_release(void* e) { if (e) ((_AeEnvHead*)e)->_ae_dtor(e); }");
    /* #2525: a closure value a holder keeps by a reference of its own (a
     * struct or message field, a global, an actor's state): retained and
     * passed through, so a store can take a view in one expression. */
    print_line(gen, "static inline _AeClosure _aether_closure_retain(_AeClosure c) { _aether_closure_env_retain(c.env); return c; }");
    /* #3062: `f() != null` with a closure made there: whether it holds a
     * function, its reference given back once that is read. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED int _aether_closure_holds_take(_AeClosure c) { int h = c.fn != 0; _aether_closure_env_release(c.env); return h; }");
    /* #2921: the journal's drop of a closure place a panic leaves. */
    print_line(gen, "static AETHER_MAYBE_UNUSED void _aether_closure_drop_unwind(const void* p) { _AeClosure* c = (_AeClosure*)p; _aether_closure_env_release(c->env); c->env = (void*)0; }");
    print_line(gen, "static AETHER_MAYBE_UNUSED void _aether_seq_drop_unwind(const void* p) { StringSeq** s = (StringSeq**)p; string_seq_free(*s); *s = (StringSeq*)0; }");
    /* #3159: the drop of a string place by its address, as own_emit_part
     * drops one (a `make` buffer's elements, freed with the buffer). */
    print_line(gen, "static AETHER_MAYBE_UNUSED void _aether_string_drop_unwind(const void* p) { const char** s = (const char**)p; aether_heap_str_free(*s); *s = (const char*)0; }");
    /* #3172: the target of a send or an ask, which panics with `why` (a
     * literal naming the operation and the place) on a null reference. */
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void* _aether_send_target(void* t, const char* why) { if (!t) aether_panic(why); return t; }");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_seq_free_place(StringSeq** p) { string_seq_free(*p); *p = (StringSeq*)0; }");
    /* #2755: a closure cell (a `fn` variable a closure writes) holds a
     * reference of its own to the closure in it, as a string cell owns its
     * string: a store gives back the one it replaces, and the last holder
     * of the cell gives back the one it holds before freeing the cell. No
     * env can hold the cell then, so the release cannot reach it again. */
    print_line(gen, "static inline void _aether_cell_release_closure(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (_aether_cell_last(h)) { _aether_closure_env_release(((_AeClosure*)cell)->env); free(h); }");
    print_line(gen, "}");
    print_line(gen, "static inline AETHER_MAYBE_UNUSED void _aether_cell_release_seq(const void* cell) {");
    print_line(gen, "    if (!cell) return;");
    print_line(gen, "    _AeCellHeader* h = (_AeCellHeader*)cell - 1;");
    print_line(gen, "    if (_aether_cell_last(h)) { string_seq_free(*(StringSeq**)cell); free(h); }");
    print_line(gen, "}");
    /* #2220: the post-store hook for `struct T @observable`. Declared
     * unconditionally (it is one prototype); only a store on an observable
     * struct field emits a call to it. Defined in runtime/aether_observe.c. */
    print_line(gen, "extern void aether_observe_notify(void* obj);");
    print_line(gen, "extern void aether_observe_notify_field(void* obj, int field);");
    /* heap.free of an @observable box removes its observers first. */
    print_line(gen, "extern int aether_unobserve_all(void* obj);");
    /* Boxed form (_AeClosureBox, from aether_closure_abi.h). Boxing is the
     * only way a valid closure pointer is ever produced, so the tag is what
     * tells a real box apart from a raw code address, which is what a bare
     * function coerced into a `ptr` slot leaves behind. Unboxing that used
     * to read `.env` off the function's own machine code and jump through it
     * (issue #1439). A box aether_closure_new() made in C is the same box. */
    print_line(gen, "static inline void* _aether_box_closure(_AeClosure c) {");
    print_line(gen, "    _AeClosureBox* p = (_AeClosureBox*)_aether_alloc(sizeof(_AeClosureBox), 0, \"out of memory boxing a closure\");");
    print_line(gen, "    p->fn = c.fn; p->env = c.env; p->tag = _AE_CLOSURE_TAG;");
    print_line(gen, "    return (void*)p;");
    print_line(gen, "}");
    /* #2523: the box for a `@noescape ptr` extern parameter. The callee
     * reads it only during the call, so it lives in a compound literal on
     * the caller's stack (`&(_AeClosureBox){ .tag = 0 }`, the enclosing
     * block's lifetime) and nothing is malloc'd or freed for it; the env
     * stays the caller's to release. */
    print_line(gen, "static inline void* _aether_box_closure_in(_AeClosureBox* p, _AeClosure c) {");
    print_line(gen, "    p->fn = c.fn; p->env = c.env; p->tag = _AE_CLOSURE_TAG;");
    print_line(gen, "    return (void*)p;");
    print_line(gen, "}");
    print_line(gen, "static inline _AeClosure _aether_unbox_closure(void* p) {");
    print_line(gen, "    if (!p || ((const _AeClosureBox*)p)->tag != _AE_CLOSURE_TAG) {");
    print_line(gen, "        aether_panic(\"unbox_closure() on a value that was never boxed. \"");
    print_line(gen, "                     \"A bare function stored into a `ptr` slot stays a raw code \"");
    print_line(gen, "                     \"pointer; only a value that crossed an `fn`-typed boundary or \"");
    print_line(gen, "                     \"went through box_closure() carries an environment. Declare the \"");
    print_line(gen, "                     \"slot `fn`, or box explicitly before storing it.\");");
    print_line(gen, "    }");
    print_line(gen, "    _AeClosure c;");
    print_line(gen, "    c.fn = ((const _AeClosureBox*)p)->fn;");
    print_line(gen, "    c.env = ((const _AeClosureBox*)p)->env;");
    print_line(gen, "    return c;");
    print_line(gen, "}");
    /* R3: `unbox_closure(p)` hands its caller a reference of its own, as
     * every call does; the box keeps the one it holds. */
    print_line(gen, "static inline _AeClosure _aether_unbox_closure_owned(void* p) {");
    print_line(gen, "    return _aether_closure_retain(_aether_unbox_closure(p));");
    print_line(gen, "}");
    /* A `ptr` slot owns nothing: `release_closure(p)` gives back the box a
     * closure was kept in (box_closure, or a closure stored into a `ptr`),
     * its reference to the env with it. */
    print_line(gen, "static inline void _aether_release_closure(void* p) {");
    print_line(gen, "    if (!p) return;");
    print_line(gen, "    _aether_closure_env_release(_aether_unbox_closure(p).env);");
    print_line(gen, "    free(p);");
    print_line(gen, "}");
    // Lazy evaluation: thunks (deferred computation with memoization)
    print_line(gen, "typedef struct { _AeClosure compute; intptr_t value; int evaluated; } _AeThunk;");
    print_line(gen, "static inline void* _aether_thunk_new(_AeClosure c) { _AeThunk* t = (_AeThunk*)_aether_alloc(sizeof(_AeThunk), 0, \"out of memory allocating a lazy value\"); t->compute = c; t->value = 0; t->evaluated = 0; return (void*)t; }");
    print_line(gen, "static inline intptr_t _aether_thunk_force(void* p) { _AeThunk* t = (_AeThunk*)p; if (!t->evaluated) { t->value = (intptr_t)((intptr_t(*)(void*))t->compute.fn)(t->compute.env); t->evaluated = 1; } return t->value; }");
    // thunk_free: free the thunk struct. The closure env is owned by
    // the closure variable (auto-deferred), not the thunk. The thunk
    // borrows the env pointer — freeing it here would double-free
    // when the closure variable's defer runs.
    print_line(gen, "static inline void _aether_thunk_free(void* p) { if (p) free(p); }");
    // Terminal raw mode helpers for interactive input
    // Only available on hosted POSIX systems (not embedded/bare-metal, ESP-IDF
    // (its termios is compiled out unless VFS termios is configured) or Windows)
    print_line(gen, "#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) && defined(__STDC_HOSTED__) && (__STDC_HOSTED__ == 1) && !defined(__arm__) && !defined(__thumb__) && !defined(ESP_PLATFORM)");
    print_line(gen, "#include <termios.h>");
    print_line(gen, "static struct termios _aether_orig_termios;");
    print_line(gen, "static void _aether_raw_mode(void) {");
    print_line(gen, "    tcgetattr(0, &_aether_orig_termios);");
    print_line(gen, "    struct termios raw = _aether_orig_termios;");
    print_line(gen, "    raw.c_lflag &= ~(ICANON | ECHO);");
    print_line(gen, "    tcsetattr(0, TCSANOW, &raw);");
    print_line(gen, "}");
    print_line(gen, "static void _aether_cooked_mode(void) {");
    print_line(gen, "    tcsetattr(0, TCSANOW, &_aether_orig_termios);");
    print_line(gen, "}");
    print_line(gen, "#else");
    print_line(gen, "static void _aether_raw_mode(void) {}");
    print_line(gen, "static void _aether_cooked_mode(void) {}");
    print_line(gen, "#endif");
    // Builder context stack: trailing blocks push/pop the return value
    /* As deep as the blocks nest (#3574): 64 slots dropped the push of a
     * block 65 deep (a builder call recursing inside its own block), and
     * that block's calls then worked on an outer block's config. */
    /* Each thread's own (#3574): a builder block runs on the thread that
     * entered it, and one stack the scheduler threads shared mixed their
     * blocks' configs, and two of them growing it at once lost a block. The
     * first _AE_CTX_INLINE entries are the thread's own storage; past them
     * the stack is on the heap, given back once the blocks are half that
     * deep again (half, so blocks going in and out at the edge do not
     * allocate each time), so a thread whose blocks have all ended holds
     * none of it. */
    /* A cooperative build (AETHER_NO_THREADING) has no thread-locals, and
     * its tasks, each with a task context (docs/design/
     * task-execution-contexts.md), must not share one stack: there the
     * stack is a block of the task's context (aether_context_local, runtime
     * ABI revision 6), and the names below read its fields. A threaded build
     * keeps the thread-locals, and its code is what it was. */
    print_line(gen, "#define _AE_CTX_INLINE 64");
    print_line(gen, "typedef void (*_aether_ctx_release_fn)(void*);");
    print_line(gen, "#if defined(AETHER_NO_THREADING)");
    print_line(gen, "typedef struct { void* inl[_AE_CTX_INLINE]; _aether_ctx_release_fn rel_inl[_AE_CTX_INLINE]; void** heap; _aether_ctx_release_fn* rel_heap; int depth; int cap; } _AeCtxStack;");
    print_line(gen, "static void _aether_ctx_stack_release(void* p) { _AeCtxStack* s = (_AeCtxStack*)p; free(s->heap); free((void*)s->rel_heap); }");
    print_line(gen, "static const char _aether_ctx_key = 0;");
    print_line(gen, "static _AeCtxStack* _aether_ctx_state(void) { _AeCtxStack* s = (_AeCtxStack*)aether_context_local(&_aether_ctx_key, sizeof(_AeCtxStack), _aether_ctx_stack_release); if (!s) aether_panic(\"builder blocks: no memory for this task's stack\"); return s; }");
    print_line(gen, "#define _aether_ctx_inline (_aether_ctx_state()->inl)");
    print_line(gen, "#define _aether_ctx_release_inline (_aether_ctx_state()->rel_inl)");
    print_line(gen, "#define _aether_ctx_heap (_aether_ctx_state()->heap)");
    print_line(gen, "#define _aether_ctx_release_heap (_aether_ctx_state()->rel_heap)");
    print_line(gen, "#define _aether_ctx_depth (_aether_ctx_state()->depth)");
    print_line(gen, "#define _aether_ctx_cap (_aether_ctx_state()->cap)");
    print_line(gen, "#else");
    print_line(gen, "#if defined(_MSC_VER)");
    print_line(gen, "#  define _AE_CTX_TLS __declspec(thread)");
    print_line(gen, "#elif defined(__GNUC__) && !defined(_WIN32) && !defined(__APPLE__)");
    print_line(gen, "#  define _AE_CTX_TLS __thread __attribute__((tls_model(\"global-dynamic\")))");
    print_line(gen, "#elif defined(__GNUC__)");
    print_line(gen, "#  define _AE_CTX_TLS __thread");
    print_line(gen, "#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L");
    print_line(gen, "#  define _AE_CTX_TLS _Thread_local");
    print_line(gen, "#else");
    print_line(gen, "#  define _AE_CTX_TLS");
    print_line(gen, "#endif");
    print_line(gen, "static _AE_CTX_TLS void* _aether_ctx_inline[_AE_CTX_INLINE];");
    print_line(gen, "static _AE_CTX_TLS _aether_ctx_release_fn _aether_ctx_release_inline[_AE_CTX_INLINE];");
    print_line(gen, "static _AE_CTX_TLS void** _aether_ctx_heap = 0;");
    print_line(gen, "static _AE_CTX_TLS _aether_ctx_release_fn* _aether_ctx_release_heap = 0;");
    print_line(gen, "static _AE_CTX_TLS int _aether_ctx_depth = 0;");
    print_line(gen, "static _AE_CTX_TLS int _aether_ctx_cap = 0;");
    print_line(gen, "#endif");
    print_line(gen, "#define _aether_ctx_stack (_aether_ctx_heap ? _aether_ctx_heap : _aether_ctx_inline)");
    print_line(gen, "#define _aether_ctx_release (_aether_ctx_release_heap ? _aether_ctx_release_heap : _aether_ctx_release_inline)");
    print_line(gen, "static inline void _aether_ctx_grow(void) { int cap = _aether_ctx_heap ? _aether_ctx_cap * 2 : _AE_CTX_INLINE * 2; void** s = (void**)malloc(sizeof(void*) * (size_t)cap); _aether_ctx_release_fn* r = (_aether_ctx_release_fn*)malloc(sizeof(_aether_ctx_release_fn) * (size_t)cap); if (!s || !r) aether_panic(\"builder blocks nest deeper than memory allows\"); memcpy(s, _aether_ctx_stack, sizeof(void*) * (size_t)_aether_ctx_depth); memcpy(r, _aether_ctx_release, sizeof(_aether_ctx_release_fn) * (size_t)_aether_ctx_depth); free(_aether_ctx_heap); free((void*)_aether_ctx_release_heap); _aether_ctx_heap = s; _aether_ctx_release_heap = r; _aether_ctx_cap = cap; }");
    print_line(gen, "static inline void _aether_ctx_fit(void) { if (!_aether_ctx_heap || _aether_ctx_depth > _AE_CTX_INLINE / 2) return; memcpy(_aether_ctx_inline, _aether_ctx_heap, sizeof(void*) * (size_t)_aether_ctx_depth); memcpy(_aether_ctx_release_inline, _aether_ctx_release_heap, sizeof(_aether_ctx_release_fn) * (size_t)_aether_ctx_depth); free(_aether_ctx_heap); free((void*)_aether_ctx_release_heap); _aether_ctx_heap = 0; _aether_ctx_release_heap = 0; _aether_ctx_cap = 0; }");
    print_line(gen, "static inline void _aether_ctx_push(void* ctx) { if (_aether_ctx_depth == (_aether_ctx_heap ? _aether_ctx_cap : _AE_CTX_INLINE)) _aether_ctx_grow(); _aether_ctx_release[_aether_ctx_depth] = 0; _aether_ctx_stack[_aether_ctx_depth++] = ctx; }");
    print_line(gen, "static inline void _aether_ctx_pop(void) { if (_aether_ctx_depth > 0) _aether_ctx_depth--; _aether_ctx_fit(); }");
    print_line(gen, "static inline void* _aether_ctx_get(void) { return _aether_ctx_depth > 0 ? _aether_ctx_stack[_aether_ctx_depth-1] : (void*)0; }");
    /* #2810: a builder call's config is released by its call only on a way
     * out of the block the call compiles (#2791); a panic leaves the block
     * by longjmp, which skips that and the pop. The entry a builder block
     * pushes records the config's release, so a `try` catching the panic
     * puts the stack back to its depth at the try and releases the configs
     * of the blocks the panic abandoned. */
    print_line(gen, "static inline void _aether_ctx_own(void* ctx, void (*release)(void*)) { if (_aether_ctx_depth > 0 && _aether_ctx_stack[_aether_ctx_depth-1] == ctx) _aether_ctx_release[_aether_ctx_depth-1] = release; }");
    print_line(gen, "static inline void _aether_ctx_unwind(int depth) { while (_aether_ctx_depth > depth) { _aether_ctx_depth--; void (*r)(void*) = _aether_ctx_release[_aether_ctx_depth]; _aether_ctx_release[_aether_ctx_depth] = 0; if (r && _aether_ctx_stack[_aether_ctx_depth]) r(_aether_ctx_stack[_aether_ctx_depth]); } _aether_ctx_fit(); }");
    /* #3574: any panic past a block, caught by a `try` or by the barrier of
     * an actor's step, which no `try` of the program's unwinds: each block
     * journals the depth below its entry (emit_trailing_block_body), and a
     * drain puts the stack back to it, releasing the block's config. A
     * handler that panicked inside blocks used to leave its thread's stack
     * that deep, so the next handler on the thread worked on the dead
     * blocks' configs, which nothing released. */
    print_line(gen, "static inline void _aether_ctx_unwind_at(const void* depth) { _aether_ctx_unwind(*(const int*)depth); }");
    /* #1704: the sandbox permission stack is SEPARATE from the builder
     * context stack above. They used to be the same array, so entering any
     * trailing block pushed that builder's config object onto the stack the
     * permission checker walks. The checker then read the config as a
     * permission list, found no entries, and denied everything: the same
     * grant that worked in a plain function was refused inside a
     * `spec.describe` block. Two different things were sharing one stack. */
    // Only emit sandbox bridge code if the program actually uses sandbox builtins.
    bool has_sandbox = uses_sandbox(program);
    gen->uses_sandbox = has_sandbox ? 1 : 0;
    /* #2955: the grant levels are each thread's, kept by the runtime
     * (runtime/aether_sandbox.c) and reached only through its functions, so
     * every program and library on one runtime image shares a thread's
     * levels: a library's export called inside another's enforce block is
     * held to that block's grants, and can only narrow them. They used to
     * live here, a stack per translation unit, with one process-wide
     * checker pointer each enforce installed and cleared: a thread leaving
     * its block switched off another thread's (or that thread called the
     * pointer just cleared), and a nested library's stack was empty, or
     * replaced the outer checker and then cleared it. A caught panic, in
     * any code, leaves the levels pushed inside its try frame (the runtime
     * does that in aether_panic); the per-thread stack was #1751's fix for
     * other threads checked against a block's grants, and stays so. */
    if (has_sandbox) {
        /* This code's identity for trusted names: a site number is unique
         * only within one program or library, and the levels are shared. */
        print_line(gen, "static AETHER_MAYBE_UNUSED char _aether_sandbox_image;");
        print_line(gen, "extern void aether_sandbox_push(void* grants);");
        print_line(gen, "extern void aether_sandbox_pop(void);");
        print_line(gen, "extern void aether_sandbox_tag_site(const void* image, int site);");
        print_line(gen, "extern int aether_sandbox_trust_enter(const void* image, int site);");
        print_line(gen, "extern void aether_sandbox_restore(int depth);");
        print_line(gen, "extern int aether_spawn_sandboxed(void* grant_list, const char* program, const char* arg);");
    }
    print_line(gen, "");
    // End of static helper definitions — close the warning suppression
    print_line(gen, "#if defined(__GNUC__) || defined(__clang__)");
    print_line(gen, "#pragma GCC diagnostic pop");
    print_line(gen, "#endif");
    print_line(gen, "");
    // Declare runtime args function (avoid full header to prevent conflicts with actor runtime)
    print_line(gen, "void aether_args_init(int argc, char** argv);");
    // main()'s status, with a failure the program noted kept (std.spec).
    print_line(gen, "int aether_main_status(int rc);");
    // Opt-in Capsicum self-sandbox hook (runtime/sandbox/capsicum_autosandbox.c).
    // No-op unless AETHER_CAPSICUM=1 and the platform is FreeBSD.
    print_line(gen, "void aether_capsicum_autosandbox(void);");
    // Windows console setup at the start of main (#2673).
    print_line(gen, "#ifdef _WIN32");
    print_line(gen, "void aether_console_init(void);");
    print_line(gen, "#endif");
    print_line(gen, "");

    // Only include actor runtime if program uses actors (its own, or a
    // binary library's: main() then runs the scheduler, #2297)
    bool has_actors = gen->lib_actors != 0;
    for (int i = 0; i < program->child_count; i++) {
        if (program->children[i] && program->children[i]->type == AST_ACTOR_DEFINITION) {
            has_actors = true;
            break;
        }
    }
    
    if (has_actors) {
        print_line(gen, "#include <stdatomic.h>");
        print_line(gen, "");
        print_line(gen, "// Aether runtime libraries");
        print_line(gen, "#include \"actor_state_machine.h\"");
        print_line(gen, "#include \"aether_send_message.h\"");
        print_line(gen, "#include \"aether_actor_thread.h\"");
        print_line(gen, "#include \"multicore_scheduler.h\"");
        print_line(gen, "#include \"aether_cpu_detect.h\"");
        print_line(gen, "#include \"aether_optimization_config.h\"");
        print_line(gen, "#include \"aether_bounds_check.h\"");
        print_line(gen, "#include \"aether_runtime_types.h\"");
        print_line(gen, "#include \"aether_compiler.h\"");
        print_line(gen, "");
        /* #3772: an actor's handlers read its atomic state fields relaxed
         * and write them with a release store (actor_state_atomic_bits in
         * codegen_actor.c), never a seq_cst one, which on x86 was a locked
         * exchange. Release, not relaxed: a thread outside the actor that
         * reads a field (`w.done`, an acquire) then sees every write the
         * handler made before it, as it did when each store was seq_cst. On
         * x86 a release store is a plain store; on ARM64 it is stlr. `++`
         * and `--` load and store, with no read-modify-write: the actor's
         * step is the field's one writer. The step wraps, as the atomic
         * increment it replaces did. The stores are functions, not macros:
         * a generated value may hold commas and preprocessor lines. */
        print_line(gen, "#define AETHER_STATE_LOAD(f) atomic_load_explicit(&(f), memory_order_relaxed)");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED void aether_state_store32(atomic_int* f, int v) {");
        print_line(gen, "    atomic_store_explicit(f, v, memory_order_release);");
        print_line(gen, "}");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED void aether_state_store64(_Atomic int64_t* f, int64_t v) {");
        print_line(gen, "    atomic_store_explicit(f, v, memory_order_release);");
        print_line(gen, "}");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED int aether_state_step32(atomic_int* f, int d, int post) {");
        print_line(gen, "    int o = atomic_load_explicit(f, memory_order_relaxed);");
        print_line(gen, "    int n = (int)((unsigned int)o + (unsigned int)d);");
        print_line(gen, "    atomic_store_explicit(f, n, memory_order_release);");
        print_line(gen, "    return post ? o : n;");
        print_line(gen, "}");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED int64_t aether_state_step64(_Atomic int64_t* f, int64_t d, int post) {");
        print_line(gen, "    int64_t o = atomic_load_explicit(f, memory_order_relaxed);");
        print_line(gen, "    int64_t n = (int64_t)((uint64_t)o + (uint64_t)d);");
        print_line(gen, "    atomic_store_explicit(f, n, memory_order_release);");
        print_line(gen, "    return post ? o : n;");
        print_line(gen, "}");
        print_line(gen, "");
        print_line(gen, "/* current_core_id and friends are reached through calls, never named:");
        print_line(gen, "   the TLS model differs between the shipped archive and the user's");
        print_line(gen, "   compiler on MinGW, and a call has one ABI either way (#1751). */");
        print_line(gen, "");
        print_line(gen, "// Benchmark timing function");
        print_line(gen, "static inline AETHER_MAYBE_UNUSED uint64_t rdtsc() {");
        print_line(gen, "#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))");
        print_line(gen, "    return __rdtsc();");
        print_line(gen, "#elif defined(__x86_64__) || defined(__i386__)");
        print_line(gen, "    unsigned int lo, hi;");
        print_line(gen, "    __asm__ __volatile__ (\"rdtsc\" : \"=a\" (lo), \"=d\" (hi));");
        print_line(gen, "    return ((uint64_t)hi << 32) | lo;");
        print_line(gen, "#elif (defined(__aarch64__) || defined(__arm__)) && defined(__unix__)");
        print_line(gen, "    struct timespec ts;");
        print_line(gen, "    clock_gettime(CLOCK_MONOTONIC, &ts);");
        print_line(gen, "    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;");
        print_line(gen, "#elif defined(__EMSCRIPTEN__)");
        print_line(gen, "    return (uint64_t)(emscripten_get_now() * 1000000.0);");
        print_line(gen, "#else");
        print_line(gen, "    return 0;");
        print_line(gen, "#endif");
        print_line(gen, "}");
        print_line(gen, "#include <stddef.h>");   /* offsetof: a reply's value (#4295) */
        /* #2528: the release of a closure handed back by an expression
         * reply, for a reply the asker never took. */
        print_line(gen, "static AETHER_MAYBE_UNUSED void _aether_release_closure_buf(void* p) { if (p) _aether_closure_env_release(((_AeClosure*)p)->env); }");
        print_line(gen, "static AETHER_MAYBE_UNUSED void _aether_release_string_buf(void* p) { if (p && *(const char**)p) aether_heap_str_free(*(const char**)p); }");
    }
    /* Every include is above this line; the program's own declarations
     * follow. */
    emit_windows_macro_undefs(gen);
    print_line(gen, "");

    // Pre-scan: merge tuple return types across all returns in each
    // function. This only mutates the AST (resolving UNKNOWN tuple
    // element types); the actual `typedef struct { ... } _tuple_...`
    // EMISSION is deferred until after the user struct bodies are
    // emitted below — a tuple whose element is a user struct (e.g.
    // `(Point, string)`) embeds that struct BY VALUE and so needs its
    // full definition visible first, else the generated C errors with
    // "unknown type name 'Point'" (issue #634). The merge must still
    // run here, before propagate_tuple_types_to_calls below.
    extern void merge_return_tuple_types(ASTNode* node, Type* merged);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (child && (child->type == AST_FUNCTION_DEFINITION || child->type == AST_BUILDER_FUNCTION) && child->node_type &&
            child->node_type->kind == TYPE_TUPLE) {
            merge_return_tuple_types(child, child->node_type);
        }
    }
    // Propagate merged return types to all function call sites in the program
    // (call node_types may have UNKNOWN elements from before the merge), for
    // definitions and for tuple-returning externs alike: call sites need to
    // know they're consuming a `_tuple_T1_T2` struct so the destructure
    // (`a, b = extern_fn(...)`) emits correctly. One walk for every
    // function (#2897).
    extern void propagate_tuple_types_to_calls(ASTNode* program);
    propagate_tuple_types_to_calls(program);
    print_line(gen, "");

    // Pre-pass: identify builder functions (first param is _ctx: ptr).
    // These get builder_context() auto-injected at call sites inside
    // trailing blocks. We walk:
    //   1. program->children — locally defined functions (incl. those
    //      cloned in by module_merge_into_program) and any locally
    //      declared externs.
    //   2. for each AST_IMPORT_STATEMENT, the imported module's externs.
    //      Module externs aren't merged into program->children; they're
    //      emitted as C declarations during the import codegen pass and
    //      otherwise live only in the module registry. To recognize
    //      std.host's manifest builders (describe, input, event, etc.)
    //      as builder funcs, we walk those externs here too.
    //
    // Function params are AST_VARIABLE_DECLARATION / AST_PATTERN_VARIABLE;
    // extern params are AST_IDENTIFIER (different parser path) but carry
    // the same .value and .node_type info we need.

    // First, helper that registers a node if its first param is _ctx: ptr.
    // (Inlined as a lambda-style block to keep the pre-pass self-contained.)
    #define MAYBE_REGISTER_BUILDER(node) do { \
        ASTNode* _n = (node); \
        if (!_n || !_n->value) break; \
        int _is_func   = _n->type == AST_FUNCTION_DEFINITION; \
        int _is_extern = _n->type == AST_EXTERN_FUNCTION; \
        if (!_is_func && !_is_extern) break; \
        for (int _j = 0; _j < _n->child_count; _j++) { \
            ASTNode* _p = _n->children[_j]; \
            if (!_p) continue; \
            if (_p->type == AST_GUARD_CLAUSE || _p->type == AST_BLOCK) continue; \
            int _ok = _p->type == AST_PATTERN_VARIABLE \
                   || _p->type == AST_VARIABLE_DECLARATION \
                   || _p->type == AST_IDENTIFIER; \
            if (_ok && _p->value && strcmp(_p->value, "_ctx") == 0 && \
                _p->node_type && _p->node_type->kind == TYPE_PTR) { \
                if (gen->builder_func_count >= gen->builder_func_capacity) { \
                    gen->builder_func_capacity = gen->builder_func_capacity ? gen->builder_func_capacity * 2 : 16; \
                    gen->builder_funcs = aether_xrealloc(gen->builder_funcs, \
                        gen->builder_func_capacity * sizeof(char*)); \
                } \
                gen->builder_funcs[gen->builder_func_count++] = strdup(_n->value); \
            } \
            break; \
        } \
    } while (0)

    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child) continue;
        if (child->type == AST_IMPORT_STATEMENT && child->value) {
            /* Walk the imported module's externs. */
            AetherModule* mod = module_find(child->value);
            if (mod && mod->ast) {
                for (int j = 0; j < mod->ast->child_count; j++) {
                    MAYBE_REGISTER_BUILDER(mod->ast->children[j]);
                }
            }
        } else {
            MAYBE_REGISTER_BUILDER(child);
        }
    }
    #undef MAYBE_REGISTER_BUILDER

    // Pre-pass: identify builder functions (marked with 'builder' keyword)
    // These get block-first execution: block fills config, then function runs with it
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child || child->type != AST_BUILDER_FUNCTION || !child->value) continue;
        if (gen->builder_func_reg_count >= gen->builder_func_reg_capacity) {
            gen->builder_func_reg_capacity = gen->builder_func_reg_capacity ? gen->builder_func_reg_capacity * 2 : 16;
            gen->builder_funcs_reg = aether_xrealloc(gen->builder_funcs_reg,
                gen->builder_func_reg_capacity * sizeof(struct BuilderFuncEntry));
        }
        gen->builder_funcs_reg[gen->builder_func_reg_count].name = strdup(child->value);
        gen->builder_funcs_reg[gen->builder_func_reg_count].factory = child->annotation ? strdup(child->annotation) : NULL;
        gen->builder_func_reg_count++;
    }
    /* #2801: a call to a builder with the default config factory is lowered
     * to `map_new()`, and a way out of its block before the builder runs to
     * `map_free` (#2791), whether or not the program imports std.map.
     * Declare both, as std.map's externs do; the import's identical
     * declarations, when there are any, are harmless. */
    for (int i = 0; i < gen->builder_func_reg_count; i++) {
        const char* f = gen->builder_funcs_reg[i].factory;
        if (!f || strcmp(f, "map_new") == 0) {
            fprintf(gen->output, "void* map_new(void);\nvoid map_free(void*);\n");
            break;
        }
    }

    /* #2520: the string literals holding a NUL, as static AetherStrings,
     * before anything of the program that may spell one. */
    emit_static_string_literals(gen, program);
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* fd = program->children[i];
        if (!fd || fd->type != AST_FAULT_DEFINITION) continue;
        for (int mi = 0; mi < fd->child_count; mi++) {
            ASTNode* m = fd->children[mi];
            if (m && m->value && m->child_count > 0)
                strmap_put(&gen->fault_members, m->value, m->children[0]);
        }
    }

    // Forward-declare struct types BEFORE function forward declarations,
    // so a function signature like `int header_flags(Header*)` resolves
    // even though the full `typedef struct Header { ... } Header;` is
    // emitted later (alongside actor / message bodies). Same shape as
    // the actor forward typedefs at line ~537. Without this, any
    // function whose param or return type is `*StructName` produces
    // `unknown type name 'StructName'` at the forward decl site.
    collect_message_values(program);   /* #4018 */
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* sd = program->children[i];
        /* #4018: a message's value struct is its message's typedef, named
         * ahead only where the program holds the message as a value. */
        if (ast_is_message_value_struct(sd) && !message_value_used(sd->value)) continue;
        if (sd && sd->type == AST_STRUCT_DEFINITION && sd->value) {
            /* `extern struct ... @c_import` — the C header owns the
             * struct AND its typedef.  Suppress even the forward
             * `typedef struct Name Name;` so it can't collide with the
             * header's.  See redis-porting-language-gaps.md "P0:
             * Header-Defined C Struct Interop". */
            if (aether_is_c_import_annotation(sd->annotation)) {
                /* Record this name so later emit sites can produce
                 * `struct Name*` (`union Name*`) instead of `Name*` when
                 * needed. */
                if (strcmp(sd->annotation, "extern_c_import_union") == 0)
                    aether_register_c_import_union(sd->value);
                else
                    aether_register_c_import_struct(sd->value);
                continue;
            }
            fprintf(gen->output, "typedef struct %s %s;\n", sd->value, sd->value);
        }
        /* Each actor's too, so the bare name is usable before the actor's
         * own `typedef struct X { ... } X;`: a function whose parameter or
         * result is `actor_ref[X]` is declared as taking or returning `X*`
         * (#3290), and a closure that captures an actor handle gets an env
         * slot typed `X` before the actor struct is emitted (#1626). C
         * allows repeating a typedef with the same definition, so the full
         * definition later is unaffected. */
        if (sd && sd->type == AST_ACTOR_DEFINITION && sd->value)
            fprintf(gen->output, "typedef struct %s %s;\n", sd->value, sd->value);
        /* #891: register each @c_struct overlay (name + fields) so member
         * access can lower to width-correct mem_get_* / set_*. No C typedef is
         * emitted — the overlay is a pure-Aether lens, not a C struct. */
        if (sd && sd->type == AST_C_STRUCT_DEF && sd->value) {
            aether_register_c_struct(sd->value);
            for (int f = 0; f < sd->child_count; f++) {
                ASTNode* fld = sd->children[f];
                if (!fld || fld->type != AST_STRUCT_FIELD || !fld->value) continue;
                const char* nested = NULL;
                const char* width = c_struct_field_width(fld->node_type, &nested);
                aether_c_struct_add_field(sd->value, fld->value, width,
                                          (long)fld->bit_width, nested);
            }
        }
    }

    /* #1242 @c_verify: check every declared overlay offset against the C
     * header's real layout, at C compile time. A @c_struct offset is written by
     * hand (Aether never sees the header), so a field added upstream shifts the
     * layout and the overlay keeps reading the old offset: right type, wrong
     * bytes, no diagnostic anywhere. The width is asserted too, since declaring
     * `int` for a `long` field reads half of it and is equally silent.
     *
     * offsetof needs the C type to be complete here, which is why this is
     * opt-in: it only works when the owning header is in scope (`cflags =
     * "-include foo.h"`). Costs nothing at runtime, the assertions vanish after
     * the C compiler checks them. */
    {
        int any_verify = 0;
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* c = program->children[i];
            if (c && c->type == AST_C_STRUCT_DEF && c->value &&
                annotation_has_marker(c->annotation, "c_verify")) { any_verify = 1; break; }
        }
        if (any_verify) {
            fprintf(gen->output, "#include <stddef.h>\n");
            for (int i = 0; i < program->child_count; i++) {
                ASTNode* sd = program->children[i];
                if (!sd || sd->type != AST_C_STRUCT_DEF || !sd->value) continue;
                if (!annotation_has_marker(sd->annotation, "c_verify")) continue;

                fprintf(gen->output,
                        "/* #1242 @c_verify %s: the C header owns the layout. */\n",
                        sd->value);
                for (int f = 0; f < sd->child_count; f++) {
                    ASTNode* fld = sd->children[f];
                    if (!fld || fld->type != AST_STRUCT_FIELD || !fld->value) continue;

                    fprintf(gen->output,
                        "_Static_assert(offsetof(%s, %s) == %ld,\n"
                        "    \"@c_struct %s: field '%s' is declared at offset %ld, "
                        "the C header puts it elsewhere\");\n",
                        sd->value, fld->value, (long)fld->bit_width,
                        sd->value, fld->value, (long)fld->bit_width);

                    /* Width: only for the field kinds whose byte size is exact.
                     * c_struct_field_width() folds anything unrecognised into
                     * "long", so asserting off its token would invent an
                     * 8-byte claim the author never made. */
                    const char* size_expr = NULL;
                    if (fld->node_type) {
                        switch (fld->node_type->kind) {
                            case TYPE_BYTE:
                            case TYPE_UINT8:  size_expr = "1"; break;
                            case TYPE_UINT16: size_expr = "2"; break;
                            case TYPE_INT:
                            case TYPE_UINT32: size_expr = "4"; break;
                            case TYPE_INT64:
                            case TYPE_UINT64: size_expr = "8"; break;
                            case TYPE_FLOAT:  size_expr = "sizeof(double)"; break;
                            case TYPE_PTR:    size_expr = "sizeof(void*)"; break;
                            default:          break;
                        }
                    }
                    if (size_expr) {
                        fprintf(gen->output,
                            "_Static_assert(sizeof(((%s*)0)->%s) == %s,\n"
                            "    \"@c_struct %s: field '%s' is declared %s bytes wide, "
                            "the C header disagrees\");\n",
                            sd->value, fld->value, size_expr,
                            sd->value, fld->value, size_expr);
                    }
                }
            }
        }
    }

    /* #891: if any @c_struct overlay exists, its field access lowers to
     * aether_mem_get_* and set_* runtime calls (linked from libaether.a). Emit
     * their prototypes here so the generated C compiles WITHOUT requiring the
     * user to `import std.mem` — the overlay IS the access surface. The
     * symbols are always linked; declaring them is a no-op if also pulled in
     * via std.mem. */
    {
        int any_overlay = 0;
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* c = program->children[i];
            if (c && c->type == AST_C_STRUCT_DEF) { any_overlay = 1; break; }
        }
        if (any_overlay) {
            fprintf(gen->output,
                "/* #891 @c_struct overlay accessors (from libaether.a) */\n"
                "extern int     aether_mem_get_byte(void*, int);\n"
                "extern int     aether_mem_set_byte(void*, int, int);\n"
                "extern int     aether_mem_get_int16(void*, int);\n"
                "extern int     aether_mem_set_int16(void*, int, int);\n"
                "extern int     aether_mem_get_uint16(void*, int);\n"
                "extern int     aether_mem_set_uint16(void*, int, int);\n"
                "extern int     aether_mem_get_int(void*, int);\n"
                "extern int     aether_mem_set_int(void*, int, int);\n"
                "extern int64_t aether_mem_get_uint32(void*, int);\n"
                "extern int     aether_mem_set_uint32(void*, int, int64_t);\n"
                "extern int64_t aether_mem_get_long(void*, int);\n"
                "extern int     aether_mem_set_long(void*, int, int64_t);\n"
                "extern double  aether_mem_get_float64(void*, int);\n"
                "extern int     aether_mem_set_float64(void*, int, double);\n"
                "extern void*   aether_mem_get_ptr(void*, int);\n"
                "extern int     aether_mem_set_ptr(void*, int, void*);\n");
        }
    }

    // #1044: first-class enum typedefs, ahead of the struct bodies (#2308):
    // a struct may hold an enum by value (`d: Dir`), and C needs the typedef
    // before the field. An enum depends on no other type, so nothing has to
    // precede it. Still before the function forward decls, so `Name` and its
    // member constants are in scope everywhere they are used.
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* ed = program->children[i];
        if (ed && ed->type == AST_ENUM_DEFINITION) {
            emit_enum_typedef(gen, ed);
        }
    }

    // Hoist FULL struct body emission to the top of the file (right
    // after forward typedefs), before any function bodies that might
    // do `view->field` member access against an imported or locally-
    // defined struct.  Without this hoist, an imported `extern struct`
    // whose AST_STRUCT_DEFINITION node is appended AFTER the function
    // definitions in the merged program tree would only have a
    // forward decl visible at the function-body emit site, producing
    // C errors like "invalid use of incomplete typedef".  Hoisting
    // here matches what a user would write in a hand-rolled .c file:
    // typedef + full body up top, function bodies below.
    //
    // #2921: every composite type a place can hold, registered before a
    // struct's functions call the retain and drop of its fields.
    own_collect_types(gen, program);
    own_collect_arm_keeps(gen);

    // Emitted in field-dependency order, not in the order the modules were
    // merged (#1856): a struct is written after every type it holds by
    // value, directly, as a fixed-size array's elements (#2432), as an
    // optional's value (#2820) or as a tuple's position, and those
    // optional and tuple typedefs go out with it. A pointer field needs
    // only the forward typedef, so a cycle through pointers stays legal; a
    // by-value cycle is not representable in C and is the type checker's
    // to reject, so the walk stops at a struct already under way.
    {
        int n = program->child_count;
        char* state = (char*)calloc((size_t)(n > 0 ? n : 1), 1);
        if (!state) {
            fprintf(stderr, "aetherc: out of memory ordering struct definitions\n");
            exit(1);
        }
        for (int i = 0; i < n; i++) {
            ASTNode* sd = program->children[i];
            /* #4018: a message's value struct goes out with its message,
             * unless a struct before it holds it (emit_struct_in_order). */
            if (sd && sd->type == AST_STRUCT_DEFINITION && !ast_is_message_value_struct(sd))
                emit_struct_in_order(gen, program, i, state);
        }
        // #914: sum/variant tagged-union typedefs, after the variant structs
        // their unions embed by value and before the function forward
        // declarations that reference `Name` in signatures. A sum a struct
        // field holds by value went out ahead of that struct (#2985).
        for (int i = 0; i < n; i++) {
            ASTNode* sd = program->children[i];
            if (sd && sd->type == AST_SUM_TYPE_DEF) emit_sum_in_order(gen, program, i, state);
        }
        free(state);
    }

    // #1132: bitstructs. Register the layout (so field access can lower to
    // shift/mask) and emit `typedef <backing> Name;`. There is deliberately no C
    // struct and no C bitfield here — the backing integer IS the value.
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* bd = program->children[i];
        if (!bd || bd->type != AST_BITSTRUCT_DEFINITION || !bd->value) continue;
        const char* backing = get_c_type(bd->node_type);
        aether_register_bitstruct(bd->value, backing);
        for (int f = 0; f < bd->child_count; f++) {
            ASTNode* fld = bd->children[f];
            if (!fld || fld->type != AST_BITSTRUCT_FIELD || !fld->value) continue;
            int is_bool = (fld->node_type && fld->node_type->kind == TYPE_BOOL);
            aether_bitstruct_add_field(bd->value, fld->value,
                                       fld->bit_lo, fld->bit_hi, is_bool);
        }
        fprintf(gen->output, "typedef %s %s;  /* bitstruct */\n", backing, bd->value);
    }
    if (g_bitstruct_count > 0) fprintf(gen->output, "\n");

    // Now that every user struct's full body is visible, emit the
    // synthesised tuple typedefs (deferred from the merge pre-scan
    // above). A tuple type embeds each element BY VALUE, so a
    // `(Point, string)` return needs `Point`'s definition first —
    // emitting the typedef here, after the struct bodies, fixes the
    // "unknown type name" errors (issue #634). Still before the
    // function forward declarations, which reference these typedefs.
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child) continue;
        if ((child->type == AST_FUNCTION_DEFINITION || child->type == AST_BUILDER_FUNCTION) &&
            child->node_type && child->node_type->kind == TYPE_TUPLE) {
            ensure_tuple_typedef(gen, child->node_type);
        }
        /* `return E from f`: f's slot, one typedef for a clause set. */
        if ((child->type == AST_FUNCTION_DEFINITION || child->type == AST_BUILDER_FUNCTION) &&
            child->value && return_from_is_target(child->value) &&
            find_function_definition_by_name(program, child->value) == child) {
            Type* rt = fn_result_type(gen, child);
            ensure_tuple_typedef(gen, rt);
            fprintf(gen->output, "typedef struct { int set; %s val; } _AeFrom_%s;\n", get_c_type(rt),
                    child->value);
        }
        // Externs with `-> (T1, T2, ...)` need the same typedef (#271).
        if (child->type == AST_EXTERN_FUNCTION && child->node_type &&
            child->node_type->kind == TYPE_TUPLE) {
            ensure_tuple_typedef(gen, child->node_type);
        }
        // Externs with tuple-typed PARAMETERS need theirs too (#1033) —
        // the prototype references the `_tuple_*` name for each by-value
        // struct param.
        if (child->type == AST_EXTERN_FUNCTION) {
            for (int j = 0; j < child->child_count; j++) {
                ASTNode* p = child->children[j];
                if (p && p->type == AST_IDENTIFIER && p->node_type &&
                    p->node_type->kind == TYPE_TUPLE) {
                    ensure_tuple_typedef(gen, p->node_type);
                }
            }
        }
        // Imported modules' externs with tuple returns — the import
        // pass forward-declares them and would otherwise reference an
        // undeclared `_tuple_T1_T2` typedef (#289).
        if (child->type == AST_IMPORT_STATEMENT && child->value) {
            AetherModule* mod_entry = module_find(child->value);
            ASTNode* mod_ast = mod_entry ? mod_entry->ast : NULL;
            if (mod_ast) {
                for (int j = 0; j < mod_ast->child_count; j++) {
                    ASTNode* decl = mod_ast->children[j];
                    if (!decl || decl->type != AST_EXTERN_FUNCTION) continue;
                    if (decl->node_type &&
                        decl->node_type->kind == TYPE_TUPLE) {
                        ensure_tuple_typedef(gen, decl->node_type);
                    }
                    // ... and their tuple-typed params (#1033).
                    for (int k = 0; k < decl->child_count; k++) {
                        ASTNode* p = decl->children[k];
                        if (p && p->type == AST_IDENTIFIER && p->node_type &&
                            p->node_type->kind == TYPE_TUPLE) {
                            ensure_tuple_typedef(gen, p->node_type);
                        }
                    }
                }
            }
        }
    }
    // #3077: and every tuple type a body uses (a local's of no signature).
    collect_tuple_typedefs(gen, program);
    // #340: emit optional typedefs (after struct bodies, before fn fwd-decls).
    collect_optional_typedefs(gen, program);

    // #2894: the struct an array result is returned in.
    collect_result_typedefs(gen, program);

    // #2921: the retain and drop of every composite type a place can hold.
    emit_own_ops(gen);

    // #2298: `@derive(schema)` field tables. Here because offsetof/sizeof
    // need every field's type complete, and T_schema()'s body (a function)
    // needs the getter declared.
    emit_schema_tables(gen, program);

    // Hoist top-level constants the same way.  Imported constants
    // (via `import mod` → cloned into the consumer's AST as
    // AST_CONST_DECLARATION with `is_imported=1`) land at the end of
    // the merged program tree, AFTER consumer function bodies that
    // may reference them.  Without this hoist, a `#define
    // mqtypes_JSOBJ_U_OFFSET (24)` produced from `const
    // JSOBJ_U_OFFSET = 24` in an imported module would appear too
    // late and the consumer's `(p + mqtypes.JSOBJ_U_OFFSET)`
    // expression would fail with `undeclared identifier`.  Same fix
    // shape as the struct hoist above. #2799: their initializers are
    // constant expressions, so a constant they name is written as its value
    // (in_const_init, the identifier case in codegen_expr.c).
    gen->in_const_init = 1;
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* cd = program->children[i];
        if (cd && cd->type == AST_CONST_DECLARATION &&
            cd->value && cd->child_count > 0 && !cd->no_static) {
            /* A no_static constant (#3892) is one the C never names: a
             * package library's its catalog records, or one only
             * initializers name, which are written as its value. */
            codegen_note_diag_pos(cd);
            codegen_note_diag_func(NULL);
            if (cd->annotation && strcmp(cd->annotation, "array_const") == 0 &&
                is_empty_slice_value(cd->children[0])) {
                /* #2767: `const NAME: T[] = []` (or `= null`) has no
                 * elements to size an array with: it is the empty slice,
                 * which every read of NAME takes it for. */
                fprintf(gen->output, "static const AetherSlice %s = {0};\n", cd->value);
            } else if (cd->annotation && strcmp(cd->annotation, "array_const") == 0) {
                // static const T NAME[] = {v1, v2, ...};
                Type* elem_type = (cd->node_type && cd->node_type->element_type)
                                  ? cd->node_type->element_type : NULL;
                const char* ctype = elem_type ? const_array_elem_c_type(elem_type) : "const char*";
                fprintf(gen->output, "static const %s %s[] = ", ctype, cd->value);
                emit_static_array_init(gen, cd->children[0], elem_type);
                fprintf(gen->output, ";\n");
            } else if (cd->annotation && strcmp(cd->annotation, "global_var") == 0) {
                // #701: mutable module-level global -> file-scope static.
                // A real lvalue (not a `#define`), so same-module functions
                // can read and write it as a plain C identifier. Record the
                // name so a bare `name = expr` inside a function body lowers
                // to a write to this static rather than a shadowing local.
                // The definition itself is emitted by emit_module_global_vars,
                // after the function prototypes.
                register_module_global_var(gen, cd->value, cd->origin_module == NULL,
                                           cd->node_type && cd->node_type->kind == TYPE_STRING
                                               ? MODULE_VAR_STRING
                                               : type_is_slice(cd->node_type) ? MODULE_VAR_SLICE
                                                                              : MODULE_VAR_OTHER);
            } else if (fn_const_decl(cd)) {
                /* #2648: emitted with the module vars, after the function
                 * prototypes and adapters (emit_module_global_vars). */
            } else {
                /* Scoped C, not a #define: a macro has no scope, so a
                 * function parameter or local spelled like the const was
                 * textually rewritten into the literal (`int SCALE` became
                 * `int (99)`), breaking the documented shadowing guarantee
                 * (#1256, docs/module-system-design.md). A file-scope
                 * static const participates in C scoping, so inner
                 * declarations shadow it naturally. */
                const char* ctype = get_c_type(cd->node_type);
                /* get_c_type already says `const char*` for strings; avoid
                 * emitting a duplicate `const const`. */
                int already_const = strncmp(ctype, "const ", 6) == 0;
                if (cd->children[0]->type == AST_STRUCT_LITERAL) {
                    /* A struct `const` of constants: its literal as an
                     * initializer list, which C takes for a static where
                     * the compound literal is not a constant. */
                    fprintf(gen->output, "static const %s %s = ", ctype, cd->value);
                    emit_static_value_init(gen, cd->children[0]);
                    fprintf(gen->output, ";\n");
                    continue;
                }
                if (cd->node_type && cd->node_type->kind == TYPE_OPTIONAL) {
                    /* #2807: an optional's constant is its own struct, as
                     * a module `var`'s is (#2800): `{0}` for `none`, a
                     * value wrapped. Given bare, C refused it. */
                    fprintf(gen->output, "static const %s %s = ", ctype, cd->value);
                    emit_static_optional_init(gen, cd->children[0], 0);
                    fprintf(gen->output, ";\n");
                    continue;
                }
                fprintf(gen->output, "static %s%s %s = (",
                        already_const ? "" : "const ", ctype, cd->value);
                generate_expression(gen, cd->children[0]);
                fprintf(gen->output, ");\n");
            }
        }
    }
    gen->in_const_init = 0;

    // Generate forward declarations for all functions FIRST so that
    // hoisted closure functions can call them without implicit declarations.
    report_actor_spawn_collisions(program);
    lane_region_prepare(gen, program);   /* #2607 */
    print_line(gen, "// Forward declarations");
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child || (child->type != AST_FUNCTION_DEFINITION && child->type != AST_BUILDER_FUNCTION)) continue;
        if (!child->value) continue;
        codegen_note_diag_pos(child);
        codegen_note_diag_func(child->value);

        // Skip if already forward-declared (pattern matching generates combined
        // functions): only the first clause of a name declares it. Through the
        // program index (#2007); scanning the earlier children for each
        // function made this loop quadratic.
        if (find_function_definition_by_name(program, child->value) != child) continue;
        lane_region_at(gen, program, child);   /* #2607 */

        // Imported functions are emitted as `static` in their definitions
        // (see generate_function_definition / generate_combined_function),
        // so the matching forward declaration must also be `static` —
        // otherwise C rejects the file with "static declaration follows
        // non-static declaration". `@c_callback` (#235) opts the function
        // out of `static` so it stays externally addressable; the forward
        // declaration follows suit. Trailing-underscore private helpers
        // (#279) match the same `static` rule. A clause set is @c_callback
        // when one of its clauses is (#2664), as its dispatcher is.
        ASTNode* cb_def = fn_c_callback_def(gen, child);
        /* #3849: an @inline function keeping an external symbol is declared
         * twice: its always-inline body, then its external definition. */
        int split = fn_inline_split(child);
        /* #4187: a recursive function's body is declared the same way, when
         * the C is optimised; otherwise its name is the function's. */
        int own_body = fn_own_body_split(gen, child);
        if (own_body) {
            fprintf(gen->output, "#ifndef AETHER_OWN_BODIES\n#define %s %s\n#else\n",
                    fn_own_body_name(child), safe_c_name(child->value));
            split = 1;
        }
        for (int pass = split ? 0 : 1; pass < 2; pass++) {
            const char* cb_sym = cb_def ? c_callback_symbol(cb_def) : NULL;
            const char* cname = cb_sym ? cb_sym : safe_c_name(child->value);
            if (pass == 0 && own_body) {
                fprintf(gen->output, "AETHER_OWN_BODY ");
                cname = fn_own_body_name(child);
            } else if (pass == 0) {
                fprintf(gen->output, "static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED ");
                cname = fn_inline_body_name(child);
            } else if (fn_is_forced_inline(child) && !split) {
                fprintf(gen->output, "static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED ");
            } else if (!cb_def && fn_has_internal_linkage(child)) {
                fprintf(gen->output, fn_is_inline_candidate(child) ? "static inline AETHER_MAYBE_UNUSED "
                                                                   : "static AETHER_MAYBE_UNUSED ");
            } else if (!cb_def && lib_fn_is_local(gen, child)) {
                fprintf(gen->output, "AETHER_LIB_LOCAL ");
            }

            // The return type and the parameters exactly as the definition
            // spells them (emit_function), so the two always agree: decided
            // once over every clause of a set, whose prototype is its
            // dispatcher's (#2645; the first clause alone declared a set whose
            // first clause returns nothing `void` against an `int` definition).
            emit_fn_result_c_type(gen, child);
            fprintf(gen->output, " %s(", cname);

            // Generate parameter types
            int param_count = fn_param_count(child);
            for (int j = 0; j < param_count; j++) {
                if (j > 0) fprintf(gen->output, ", ");
                /* A list pattern's position is a slice, as the definition and a
                 * set's dispatcher spell it (#2898). */
                Type* pt = fn_param_type_at(gen, child, j);
                /* #750: fn-ptr param → abstract declarator `R (*)(T1,T2)`
                 * so the prototype matches the definition. */
                if (is_fnptr_type(pt)) {
                    emit_fnptr_decl(gen, pt, NULL);
                } else {
                    generate_type(gen, pt);
                }
            }
            // Builder functions get hidden void* _builder as last parameter
            if (child->type == AST_BUILDER_FUNCTION) {
                if (param_count > 0) fprintf(gen->output, ", ");
                fprintf(gen->output, "void*");
                param_count++;
            }
            // C-variadic function: trailing `...` in the prototype, matching
            // the definition (see generate_function_definition).
            if (annotation_has_marker(child->annotation, "varargs")
                && param_count > 0) {
                fprintf(gen->output, ", ...");
            } else if (param_count == 0) {
                fprintf(gen->output, "void");
            }
            fprintf(gen->output, pass == 0 && own_body ? ");\n#endif\n" : ");\n");
        }
    }
    lane_region_close(gen);   /* #2607 */

    emit_sandbox_trust_wrappers(gen, program);

    // Forward declarations for actor spawn functions (actors can spawn other actors
    // from within receive handlers, which appear before the spawn function definition)
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child || child->type != AST_ACTOR_DEFINITION || !child->value) continue;
        fprintf(gen->output, "struct %s* spawn_%s(int preferred_core);\n", child->value, child->value);
    }
    print_line(gen, "");

    // Hoist extern declarations BEFORE closure emission so that closure
    // bodies which call imported externs (e.g. a `callback { argv =
    // list_new() }` block where list_new is `extern`'d in
    // contrib.aeocha) see a real prototype, not the C90 implicit-int
    // fallback. Without this hoist, closures emitted at line ~1830 would
    // appear in the C file before `void* list_new();` from the import
    // walk at line ~1881, and gcc/clang would reject the file with
    // "conflicting types" once the late prototype lands.
    //
    // Two sources walked: (1) locally declared `extern` (sibling of
    // function definitions in program->children), (2) externs reachable
    // through `import M` — for each import statement, walk the imported
    // module's AST and emit every extern. Same registry-lookup shape as
    // the (now removed) late emission inside the AST_IMPORT_STATEMENT
    // handler.
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child) continue;
        if (child->type == AST_EXTERN_FUNCTION && child->value) {
            generate_extern_declaration(gen, child);
        } else if (child->type == AST_IMPORT_STATEMENT && child->value) {
            AetherModule* mod_entry = module_find(child->value);
            ASTNode* mod_ast = mod_entry ? mod_entry->ast : NULL;
            if (mod_ast) {
                for (int j = 0; j < mod_ast->child_count; j++) {
                    ASTNode* decl = mod_ast->children[j];
                    if (decl && decl->type == AST_EXTERN_FUNCTION && decl->value) {
                        generate_extern_declaration(gen, decl);
                    }
                }
            }
        }
    }
    print_line(gen, "");

    // Discover and emit closures AFTER forward declarations so hoisted
    // closure functions can call user-defined functions without
    // implicit function declaration errors (C99+).
    discover_closures(gen, program);
    // L4 validation: reject closures inside actor handlers that write
    // to actor state fields. aether_error_report increments the error
    // count; aetherc.c should check aether_error_count() after
    // generate_program returns and bail if non-zero.
    validate_closure_state_mutations(gen, program);

    /* Bare-fn → fn-typed-slot adapter discovery (ASK 3). Pre-walk the
     * program to register every bare-fn wrapped at a coercion site
     * (mirrors the lazy registration in the wrap codegen path). Run this
     * BEFORE closure bodies are emitted: a closure body can itself wrap a
     * bare fn (`runit(val)` inside a `callback { }`), and #943 showed the
     * emitted closure function then referenced an adapter that was only
     * defined later — undeclared in the closure's TU. Emitting the adapter
     * FORWARD DECLARATIONS before the closures fixes the ordering; the full
     * bodies still come after (they call the user fns by their real C name,
     * so they must follow the user fn definitions). */
    discover_bare_fn_adapters(gen);
    emit_bare_fn_adapter_decls(gen);
    emit_module_global_vars(gen, program);   /* #2623: after the prototypes */

    if (gen->closure_count > 0) {
        print_line(gen, "// Closure declarations");
        emit_closure_declarations(gen);
    }

    /* docs/quote.md: one tree builder per quote. After the struct
     * definitions, whose cell releases a struct capture names. */
    {
        int any = 0;
        for (int qi = 0; qi < quote_count(); qi++) {
            QuoteInfo* q = quote_at(qi);
            if (!q || !q->scope) continue;
            if (!any) { quote_emit_prototypes(gen->output); any = 1; }
            const char** rel = q->ncaps ? (const char**)calloc((size_t)q->ncaps, sizeof(char*)) : NULL;
            for (int k = 0; k < q->ncaps; k++)
                rel[k] = promoted_cell_release_fn(gen, get_c_type(q->caps[k].var_type));
            quote_emit_builder(gen->output, qi, rel);
            free(rel);
        }
    }

    emit_bare_fn_adapters(gen);
    fflush(gen->output);
    gen->defer_proto_pos = ftell(gen->output);   /* #2923: emit_defer_thunks */
    /* #3574: the nodes held ahead of their statements for their depth,
     * found before any function body is written. */
    codegen_mark_depth(gen, program);

    // (reachable_funcs computed earlier, before the forward-decl loop.)

    /* Defined after the loop, once every message is (#3142); the spawns in
     * it store it. */
    if (program_releases_messages(gen))
        print_line(gen, "static void _aether_release_message(int type, void* payload);");

    /* Every message before the actors and functions that send it or
     * handle it (#3341). */
    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        /* #4018: not one a struct holding it emitted already. */
        if (child && child->type == AST_MESSAGE_DEFINITION && child->value &&
            !lookup_message(gen->message_registry, child->value))
            emit_message_definition(gen, child);
    }

    for (int i = 0; i < program->child_count; i++) {
        ASTNode* child = program->children[i];
        if (!child) continue;
        lane_region_at(gen, program, child);   /* #2607 */

        switch (child->type) {
            case AST_MODULE_DECLARATION:
                // Module declaration: just a comment in generated C
                print_line(gen, "// Module: %s", child->value ? child->value : "unnamed");
                print_line(gen, "");
                break;
            case AST_IMPORT_STATEMENT:
                // Import statement: extern declarations were already
                // hoisted to the forward-decl section above so closures
                // can see them. Here we only emit a marker comment for
                // C-output readability.
                if (child->value) {
                    const char* alias = NULL;
                    if (child->child_count > 0) {
                        ASTNode* last = child->children[child->child_count - 1];
                        if (last && last->type == AST_IDENTIFIER) {
                            alias = last->value;
                        }
                    }
                    if (alias) {
                        print_line(gen, "// Import: %s as %s", child->value, alias);
                    } else {
                        print_line(gen, "// Import: %s", child->value);
                    }
                }
                break;
            case AST_EXPORT_STATEMENT:
                // Export: just generate the item (exports are implicit in C)
                if (child->child_count > 0) {
                    ASTNode* exported = child->children[0];
                    print_line(gen, "// Exported:");
                    switch (exported->type) {
                        case AST_FUNCTION_DEFINITION:
                            // Handle exports like regular functions (pattern matching aware)
                            if (exported->value && !is_function_generated(gen, exported->value)) {
                                int clause_count = 0;
                                ASTNode** clauses = collect_function_clauses(program, exported->value, &clause_count);
                                if (clause_count > 1) {
                                    generate_combined_function(gen, clauses, clause_count);
                                } else {
                                    generate_function_definition(gen, exported);
                                }
                                mark_function_generated(gen, exported->value);
                                free(clauses);
                            }
                            break;
                        case AST_STRUCT_DEFINITION:
                            generate_struct_definition(gen, exported);
                            break;
                        case AST_ACTOR_DEFINITION:
                            generate_actor_definition(gen, exported);
                            break;
                        default:
                            break;
                    }
                }
                break;
            case AST_ACTOR_DEFINITION:
                generate_actor_definition(gen, child);
                // The --emit-header file (#2517, see the message case below).
                if (gen->header_file) {
                    emit_actor_to_header(gen, child);
                }
                break;
            case AST_MESSAGE_DEFINITION:
                // Emitted ahead of this loop with every other message
                // (emit_message_definition, #3341).
                break;
            case AST_BUILDER_FUNCTION:
            case AST_FUNCTION_DEFINITION:
                // Check if this function was already generated (handles pattern matching clauses)
                if (child->value && !is_function_generated(gen, child->value)) {
                    int clause_count = 0;
                    ASTNode** clauses = collect_function_clauses(program, child->value, &clause_count);

                    if (clause_count > 1) {
                        // Multiple clauses - generate combined function
                        generate_combined_function(gen, clauses, clause_count);
                    } else {
                        // Single clause - use standard generation
                        generate_function_definition(gen, child);
                    }

                    mark_function_generated(gen, child->value);
                    free(clauses);
                }
                break;
            case AST_STRUCT_DEFINITION:
                // Already emitted in the hoisted struct-body pass above
                // (before function forward decls), so function bodies
                // that do `view->field` member access see the full
                // struct layout regardless of where the struct decl
                // appeared in the merged program tree.
                break;
            case AST_SUM_TYPE_DEF:
                // #914: the tagged-union typedef was emitted in the hoisted
                // type pass above; nothing to emit for the declaration here.
                break;
            case AST_CFN_TYPE_DEF:
                // #2200: a named function-pointer type emits no C of its own.
                // Every use was rewritten to its signature by the checker;
                // storage is `void*` and each call site carries the cast.
                break;
            case AST_MAIN_FUNCTION:
                generate_main_function(gen, child);
                break;
            case AST_EXTERN_FUNCTION:
                // Already emitted in the forward-decl hoist pass above —
                // closures need extern prototypes visible before their
                // bodies, so all extern decls are hoisted there.
                break;
            case AST_CONST_DECLARATION:
                // Already emitted in the hoisted const-#define pass above.
                // Hoist matches the struct-definition hoist so imported
                // constants are visible to consumer function bodies
                // regardless of where the AST node appears in the
                // merged program tree.
                break;
            default:
                break;
        }
    }
    lane_region_close(gen);   /* #2607 */

    /* Closure BODIES, after the loop above has emitted the message
     * definitions (and so registered them with gen->message_registry).
     * A body containing `a ? Msg {}` needs that registry populated; the
     * forward declarations went out early, before this loop. (#1626) */
    if (gen->closure_count > 0) {
        print_line(gen, "// Closure definitions");
        emit_closure_definitions(gen);
    }
    emit_release_message_function(gen, program);

    /* #2297: register this image's @c_callback functions by name at load,
     * so a runtime linked as a shared library (which binds its own calls to
     * its own symbols) can still reach the hooks a program supplies. */
    {
        int n_cb = 0;
        for (int i = 0; i < program->child_count; i++) {
            ASTNode* f = program->children[i];
            if (f && f->type == AST_EXPORT_STATEMENT && f->child_count > 0) f = f->children[0];
            /* Once per symbol: a clause set's first annotated clause. */
            if (f && f->type == AST_FUNCTION_DEFINITION && fn_c_callback_def(gen, f) == f) n_cb++;
        }
        if (n_cb > 0) {
            /* The reference is weak on ELF and Mach-O: a library linked with
             * its runtime symbols left to the host (a raw `cc -shared`)
             * has no registry until a host provides one, and loading it,
             * which runs this constructor, must not fail on the missing
             * symbol. A PE DLL is always fully linked, and a weak undefined
             * reference does not bind to a DLL import there. */
            fprintf(gen->output,
                "\n/* @c_callback registry (#2297): hooks reach a shared runtime by name. */\n"
                "#if defined(__GNUC__) || defined(__clang__)\n"
                "#if defined(_WIN32) || defined(__CYGWIN__)\n"   /* PE: Cygwin and MSYS2's gcc define no _WIN32 */
                "extern void aether_callback_register(const char*, void*);\n"
                "#define AE_CALLBACK_REGISTRY_PRESENT 1\n"
                "#else\n"
                "extern void aether_callback_register(const char*, void*) __attribute__((weak));\n"
                "#define AE_CALLBACK_REGISTRY_PRESENT (aether_callback_register != 0)\n"
                "#endif\n"
                "__attribute__((constructor)) static void _aether_register_c_callbacks(void) {\n"
                "    if (!(AE_CALLBACK_REGISTRY_PRESENT)) return;\n");
            for (int i = 0; i < program->child_count; i++) {
                ASTNode* f = program->children[i];
                if (f && f->type == AST_EXPORT_STATEMENT && f->child_count > 0) f = f->children[0];
                if (!f || f->type != AST_FUNCTION_DEFINITION || fn_c_callback_def(gen, f) != f) continue;
                const char* sym = c_callback_symbol(f);
                if (!sym) continue;
                fprintf(gen->output, "    aether_callback_register(\"%s\", (void*)%s);\n", sym, sym);
            }
            fprintf(gen->output, "}\n#undef AE_CALLBACK_REGISTRY_PRESENT\n#endif\n");
        }
    }

    // --emit=lib / --emit=both: append aether_<name> alias stubs that form
    // the public FFI surface. Must come after all normal function emission
    // so the aliases see the wrapped functions via their forward decls.
    emit_lib_alias_stubs(gen, program);

    // --emit=lib / --emit=both: append the symbol-catalog metadata
    // (issue #403). Auto-included on every library build so consumers
    // get function-name → C-symbol → signature → source-location
    // introspection by dlsym'ing `aether_lib_meta`. The CLI tool
    // `ae lib-info <path>` walks the same struct for human-readable
    // dumps. Must come after emit_lib_alias_stubs because the
    // metadata's `c_symbol` field references the alias names.
    emit_lib_metadata(gen, program);

    // --emit-main=<func> shim: with --emit=lib, append a thin main(argc,argv)
    // that calls the named function. Closes the exe/lib symmetry — one .c
    // ships as both a loadable library and a binary. Issue #268.3.
    emit_main_shim_for_target(gen, program);
    emit_defer_thunks(gen);
    /* Last of all: it writes the file over from the literals' place on. */
    emit_used_static_string_literals(gen);

    // Close header file if emitting
    if (gen->emit_header && gen->header_file) {
        emit_header_epilogue(gen);
    }
}
