/* #4174: the generated C, divided so that a C compiler can compile it as
 * several units at once.
 *
 * The program stays one file. Every unit is a compile of that file with its
 * own -DAETHER_UNIT=k, and sees every type, prototype and small function; the
 * body of a larger function is there in one unit only:
 *
 *     AETHER_UNIT_FN int f(int x) AETHER_UNIT_SYM(f);
 *     #if AETHER_UNIT_IN(2)
 *     AETHER_UNIT_FN int f(int x) { ... }
 *     #endif
 *
 * Compiled without AETHER_UNIT the file is the whole program, as before the
 * pass: AETHER_UNIT_FN is `static` and AETHER_UNIT_IN is true.
 *
 * The pass reads the finished file, not the AST: the generator writes
 * top-level C from some 400 places, and what matters here is what C they
 * wrote. It knows the forms the generator uses. A file with anything else in
 * it is left as it was (c_units_divide returns 0) and compiles as one unit.
 *
 * What is written once, whatever the number of units:
 *   - a function that is not inline and not small, and every exported one;
 *   - a function with a `static` local of its own, inline or not, and one the
 *     program runs at its start (a constructor);
 *   - a function of the program whose address is used: it has one address;
 *   - a variable, and a constant whose address is used (a context key is
 *     told from another by its address).
 * What every unit has its own copy of: types, constants, and the inline and
 * small functions, so they are inlined as they were. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aether_strmap.h"
#include "c_units.h"

/* A `static` function shorter than this is copied into every unit: the C
 * compiler inlines one of this size, and a call into another unit is not
 * inlined. */
#define SMALL_FN_BYTES 600

typedef enum {
    IT_OTHER,      /* a directive, a type, a declaration left as it is */
    IT_FN,         /* a function's definition */
    IT_PROTO,      /* a `static` function's prototype */
    IT_DATA        /* a variable or a constant, defined */
} ItemKind;

typedef struct {
    ItemKind kind;
    size_t start, end;      /* the item's text */
    size_t head_end;        /* its text up to the body or the initializer */
    size_t static_at;       /* the word `static`, or (size_t)-1 */
    size_t inline_at;       /* the word `inline`, or (size_t)-1 */
    size_t name_at, name_len;
    int is_inline;
    int always_inline;      /* its body has to be where it is called */
    int at_start;           /* a constructor or a destructor */
    int is_const;
    int unsized;            /* `name[] = ...` */
    int shared;             /* written once */
    int unit;
} Item;

typedef struct {
    const char* s;
    size_t n;
    Item* items;
    int count, cap;
    int bad;                /* a form the pass does not know, or no memory */
    size_t bad_at;          /* where */
} Units;

static void refuse(Units* u, size_t at) {
    if (!u->bad) u->bad_at = at;
    u->bad = 1;
}

/* What the file says of a name outside its own declaration. */
#define USE_ADDRESS 1       /* `&name` */
#define USE_VALUE   2       /* `name`, not called: of a function, its address */
#define USE_SIZEOF  4
#define NAME_SHARED 8       /* a function written once */
#define KNOWN      16       /* the name is one the pass asks about */

static int is_word(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$'; }

static int word_is(const char* s, size_t at, size_t len, const char* w) {
    return strlen(w) == len && memcmp(s + at, w, len) == 0;
}

/* The end of the comment, string or character literal at `i`, or `i`. */
static size_t skip_literal(const char* s, size_t n, size_t i) {
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
        while (i < n && s[i] != '\n') i++;
        return i;
    }
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
        for (i += 2; i + 1 < n; i++)
            if (s[i] == '*' && s[i + 1] == '/') return i + 2;
        return n;
    }
    if (s[i] == '"' || s[i] == '\'') {
        char q = s[i];
        for (i++; i < n && s[i] != q; i++)
            if (s[i] == '\\') i++;
        return i < n ? i + 1 : n;
    }
    return i;
}

/* The end of the directive at `i`, its continued lines with it. */
static size_t skip_directive(const char* s, size_t n, size_t i) {
    while (i < n && s[i] != '\n') {
        if (s[i] == '\\' && i + 1 < n && s[i + 1] == '\n') i++;
        else if (s[i] == '\\' && i + 2 < n && s[i + 1] == '\r' && s[i + 2] == '\n') i += 2;
        i++;
    }
    return i;
}

static Item* add_item(Units* u) {
    if (u->count == u->cap) {
        int cap = u->cap ? u->cap * 2 : 1024;
        Item* grown = realloc(u->items, sizeof(Item) * (size_t)cap);
        if (!grown) { refuse(u, 0); return NULL; }
        u->items = grown;
        u->cap = cap;
    }
    Item* it = &u->items[u->count++];
    memset(it, 0, sizeof(*it));
    it->static_at = it->inline_at = (size_t)-1;
    return it;
}

/* Back from `end` over blanks to `from`. */
static size_t back_blank(const char* s, size_t from, size_t end) {
    while (end > from && isspace((unsigned char)s[end - 1])) end--;
    return end;
}

/* The `(` that the `)` just before `end` closes, or (size_t)-1. The heads this
 * reads hold no literal. */
static size_t back_group(const char* s, size_t from, size_t end, char open, char close) {
    int depth = 0;
    for (size_t i = end; i > from; i--) {
        if (s[i - 1] == close) depth++;
        else if (s[i - 1] == open && --depth == 0) return i - 1;
    }
    return (size_t)-1;
}

static int take_word_before(Units* u, Item* it, size_t from, size_t end) {
    size_t b = end;
    while (b > from && is_word(u->s[b - 1])) b--;
    if (b == end || isdigit((unsigned char)u->s[b])) return 0;
    it->name_at = b;
    it->name_len = end - b;
    return 1;
}

/* The name of the function whose head is [start, end): the word before its
 * parameters, `name(...)` or `(name)(...)`. */
static int function_name(Units* u, Item* it, size_t end) {
    const char* s = u->s;
    end = back_blank(s, it->start, end);
    for (;;) {
        if (end <= it->start || s[end - 1] != ')') return 0;
        size_t open = back_group(s, it->start, end, '(', ')');
        if (open == (size_t)-1) return 0;
        size_t e = back_blank(s, it->start, open);
        if (e > it->start && s[e - 1] == ')') {
            size_t o = back_group(s, it->start, e, '(', ')');
            if (o == (size_t)-1) return 0;
            size_t w = o + 1;
            while (w < e - 1 && is_word(s[w])) w++;
            return w == e - 1 && take_word_before(u, it, it->start, w);
        }
        if (!take_word_before(u, it, it->start, e)) return 0;
        /* An attribute after the parameters. */
        if (!word_is(s, it->name_at, it->name_len, "__attribute__")) return 1;
        end = back_blank(s, it->start, it->name_at);
    }
}

/* The name of the variable declared by [start, end), and whether it is a
 * constant and an array with its size left to its initializer. */
static int data_name(Units* u, Item* it, size_t end) {
    const char* s = u->s;
    end = back_blank(s, it->start, end);
    while (end > it->start && s[end - 1] == ']') {
        size_t o = back_group(s, it->start, end, '[', ']');
        if (o == (size_t)-1) return 0;
        it->unsized = back_blank(s, o + 1, end - 1) == o + 1;
        end = back_blank(s, it->start, o);
    }
    if (end > it->start && s[end - 1] == ')') {
        /* `T (*name)(params)`: never a constant. */
        for (size_t i = it->start; i + 1 < end; i++) {
            if (s[i] != '(' || s[i + 1] != '*') continue;
            size_t b = i + 2;
            while (b < end && !is_word(s[b])) b++;
            size_t e = b;
            while (e < end && is_word(s[e])) e++;
            it->name_at = b;
            it->name_len = e - b;
            return e > b;
        }
        return 0;
    }
    if (!take_word_before(u, it, it->start, end)) return 0;
    /* Of a pointer, the `const` that counts is the one after the last `*`. */
    size_t from = it->start;
    for (size_t i = it->start; i < it->name_at; i++)
        if (s[i] == '*') from = i + 1;
    for (size_t i = from; i < it->name_at;) {
        if (!is_word(s[i])) { i++; continue; }
        size_t e = i;
        while (e < it->name_at && is_word(s[e])) e++;
        if (word_is(s, i, e - i, "const")) it->is_const = 1;
        i = e;
    }
    return 1;
}

/* The nesting where a conditional inside an item began: its other arms begin
 * there too (`struct A {` in each arm of an #if opens one brace, not two). */
#define COND_DEPTH 32
typedef struct {
    int brace, paren, bracket;
} Nesting;

/* Whether the name of the directive at `i` begins with `w`. */
static int directive_is(const Units* u, size_t i, const char* w) {
    i++;
    while (i < u->n && (u->s[i] == ' ' || u->s[i] == '\t')) i++;
    size_t len = strlen(w);
    return u->n - i > len && memcmp(u->s + i, w, len) == 0;
}

/* Reads one top-level item whose first character is at `i`; returns its end. */
static size_t read_item(Units* u, size_t i) {
    const char* s = u->s;
    size_t n = u->n;
    Item* it = add_item(u);
    if (!it) return n;
    it->start = i;
    int brace = 0, paren = 0, bracket = 0;
    Nesting cond[COND_DEPTH];
    int conds = 0;
    int straddles = 0;              /* part of it is in a conditional it does not hold */
    size_t body = (size_t)-1, init = (size_t)-1, first_paren = (size_t)-1;
    size_t w0 = i, w0_len = 0;      /* the first word that is no attribute */
    int comma_after_init = 0;
    size_t word_count = 0;
    int macro = 0;                  /* the item is so far `WORD(` */
    while (i < n) {
        char c = s[i];
        if (c == '#' && (i == 0 || s[i - 1] == '\n')) {
            if (directive_is(u, i, "if")) {
                if (conds == COND_DEPTH) { refuse(u, it->start); return n; }
                cond[conds].brace = brace;
                cond[conds].paren = paren;
                cond[conds++].bracket = bracket;
            } else if (directive_is(u, i, "el")) {
                if (!conds) {
                    /* The arm the item began in is over; this one begins it
                     * again. */
                    straddles = 1;
                    brace = paren = bracket = 0;
                } else {
                    brace = cond[conds - 1].brace;
                    paren = cond[conds - 1].paren;
                    bracket = cond[conds - 1].bracket;
                }
            } else if (directive_is(u, i, "endif")) {
                if (conds) conds--;
                else straddles = 1;
            }
            i = skip_directive(s, n, i);
            continue;
        }
        size_t past = skip_literal(s, n, i);
        if (past != i) { i = past; continue; }
        if (is_word(c)) {
            size_t e = i;
            while (e < n && is_word(s[e])) e++;
            word_count++;
            if (!w0_len && !paren && !word_is(s, i, e - i, "__declspec") &&
                !word_is(s, i, e - i, "__attribute__")) {
                w0 = i;
                w0_len = e - i;
            }
            if (brace == 0 && paren == 0 && init == (size_t)-1) {
                if (word_is(s, i, e - i, "static")) it->static_at = i;
                if (word_is(s, i, e - i, "inline")) { it->is_inline = 1; it->inline_at = i; }
                if (word_is(s, i, e - i, "AETHER_ALWAYS_INLINE")) it->is_inline = it->always_inline = 1;
            }
            if (body == (size_t)-1 && init == (size_t)-1 &&
                (word_is(s, i, e - i, "constructor") || word_is(s, i, e - i, "destructor")))
                it->at_start = 1;
            i = e;
            continue;
        }
        int top = brace == 0 && paren == 0 && bracket == 0;
        if (c == '{') {
            if (top && body == (size_t)-1) body = i;
            brace++;
        } else if (c == '}') {
            brace--;
        } else if (c == '(') {
            if (top && first_paren == (size_t)-1) {
                first_paren = i;
                macro = word_count == 1 && w0_len;
            }
            paren++;
        } else if (c == ')') {
            paren--;
        } else if (c == '[') {
            bracket++;
        } else if (c == ']') {
            bracket--;
        } else if (c == '=' && top && init == (size_t)-1) {
            init = i;
        } else if (c == ',' && top && init != (size_t)-1) {
            comma_after_init = 1;
        }
        i++;
        if (brace < 0 || paren < 0 || bracket < 0) { refuse(u, it->start); return n; }
        if (brace || paren || bracket) continue;
        if (macro && c == ')') {
            /* A macro's use on a line of its own, with no `;`. */
            macro = 0;
            size_t a = i;
            while (a < n && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
            int line_ends = a == n || s[a] == '\n';
            while (a < n && isspace((unsigned char)s[a])) a++;
            if (line_ends && (a == n || s[a] != '{')) { it->end = i; return i; }
        }
        int type_item = word_is(s, w0, w0_len, "typedef") ||
                        ((word_is(s, w0, w0_len, "struct") || word_is(s, w0, w0_len, "union") ||
                          word_is(s, w0, w0_len, "enum")) &&
                         (first_paren == (size_t)-1 || (body != (size_t)-1 && body < first_paren)) &&
                         init == (size_t)-1);
        if (c == '}' && !type_item && init == (size_t)-1 && first_paren != (size_t)-1 &&
            first_paren < body) {
            /* A function's definition ends at its brace. */
            it->end = i;
            it->head_end = body;
            it->kind = IT_FN;
            if (straddles || conds) refuse(u, it->start);
            if (!function_name(u, it, body)) refuse(u, it->start);
            return i;
        }
        if (c != ';') continue;
        it->end = i;
        it->head_end = init != (size_t)-1 ? init : i - 1;
        if (type_item || word_is(s, w0, w0_len, "extern") ||
            word_is(s, w0, w0_len, "_Static_assert") || word_count == 0) return i;
        if (straddles || conds) { refuse(u, it->start); return i; }
        int is_static = it->static_at != (size_t)-1;
        int function_like = first_paren != (size_t)-1 && init == (size_t)-1 &&
                            /* `T (*name)(...)` is a variable */
                            !(s[first_paren + 1] == '*');
        if (function_like) {
            /* `T name[(N)]` has its paren inside a bracket, so not at the top. */
            if (!is_static) return i;    /* a prototype, or a macro's use */
            it->kind = IT_PROTO;
            if (!function_name(u, it, it->head_end)) refuse(u, it->start);
            return i;
        }
        if (comma_after_init || body < init) { refuse(u, it->start); return i; }
        it->kind = IT_DATA;
        if (!data_name(u, it, it->head_end)) refuse(u, it->start);
        return i;
    }
    refuse(u, it->start);     /* the file ended inside an item */
    return n;
}

static void read_items(Units* u) {
    size_t i = 0;
    while (i < u->n && !u->bad) {
        char c = u->s[i];
        if (isspace((unsigned char)c)) { i++; continue; }
        size_t start = i;
        if (c == '#') i = skip_directive(u->s, u->n, i);
        else if ((i = skip_literal(u->s, u->n, i)) == start) { i = read_item(u, i); continue; }
        Item* it = add_item(u);
        if (it) { it->start = start; it->end = i; }
    }
}

static char* item_name(const Units* u, const Item* it) {
    char* name = malloc(it->name_len + 1);
    if (!name) return NULL;
    memcpy(name, u->s + it->name_at, it->name_len);
    name[it->name_len] = '\0';
    return name;
}

/* How the file uses each name the pass may write once: a word that is one of
 * `names`, anywhere but where it is declared. */
static void read_uses(Units* u, StrMap* names) {
    const char* s = u->s;
    size_t n = u->n;
    char prev = 0;                      /* the last character that is no blank */
    int after_sizeof = 0;
    char word[512];
    for (size_t i = 0; i < n;) {
        size_t past = skip_literal(s, n, i);
        if (past != i) {
            if (s[i] != '/') prev = '"';
            i = past;
            continue;
        }
        char c = s[i];
        if (!is_word(c)) {
            if (!isspace((unsigned char)c)) {
                if (c != '(') after_sizeof = 0;
                prev = c;
            }
            i++;
            continue;
        }
        size_t e = i;
        while (e < n && is_word(s[e])) e++;
        if (e - i < sizeof(word)) {
            memcpy(word, s + i, e - i);
            word[e - i] = '\0';
            intptr_t known = (intptr_t)strmap_get(names, word);
            if (known) {
                size_t a = e;
                while (a < n && isspace((unsigned char)s[a])) a++;
                int called = a < n && (s[a] == '(' || s[a] == ')');
                /* `(name)(...)`, the form that keeps a macro out. */
                if (called && s[a] == ')') called = a + 1 < n && s[a + 1] == '(' && prev == '(';
                if (prev == '&') known |= USE_ADDRESS;
                if (!called) known |= USE_VALUE;
                if (after_sizeof) known |= USE_SIZEOF;
                strmap_put(names, word, (void*)known);
            }
            after_sizeof = strcmp(word, "sizeof") == 0;
        }
        prev = 'a';
        i = e;
    }
}

/* Has the body [from, to) a `static` local? */
static int has_static_local(const Units* u, size_t from, size_t to) {
    for (size_t i = from; i < to;) {
        size_t past = skip_literal(u->s, to, i);
        if (past != i) { i = past; continue; }
        if (!is_word(u->s[i])) { i++; continue; }
        size_t e = i;
        while (e < to && is_word(u->s[e])) e++;
        if (word_is(u->s, i, e - i, "static")) return 1;
        i = e;
    }
    return 0;
}

/* The generator's own functions, whose addresses are called and never
 * compared; any other name is the program's. */
static int generators_name(const char* name) {
    return name[0] == '_' || strncmp(name, "aether_", 7) == 0;
}

/* Which items are written once. */
static void choose_shared(Units* u, StrMap* names) {
    for (int i = 0; i < u->count && !u->bad; i++) {
        Item* it = &u->items[i];
        if (it->kind != IT_FN && it->kind != IT_DATA) continue;
        char* name = item_name(u, it);
        if (!name) { refuse(u, it->start); return; }
        intptr_t use = (intptr_t)strmap_get(names, name);
        if (it->kind == IT_DATA) {
            it->shared = it->static_at == (size_t)-1 || !it->is_const || (use & USE_ADDRESS);
            /* Other units see `extern T name[]`, which has no size to ask. */
            if (it->shared && it->unsized && (use & USE_SIZEOF)) refuse(u, it->start);
        } else {
            it->shared = it->static_at == (size_t)-1 ||
                         (!it->is_inline && it->end - it->start >= SMALL_FN_BYTES) ||
                         ((use & (USE_ADDRESS | USE_VALUE)) && !generators_name(name)) ||
                         it->at_start || has_static_local(u, it->head_end, it->end);
            if (it->always_inline && it->static_at != (size_t)-1) {
                it->shared = 0;
                if (has_static_local(u, it->head_end, it->end)) refuse(u, it->start);
            }
            if (it->shared && it->static_at != (size_t)-1)
                strmap_put(names, name, (void*)(use | NAME_SHARED));
        }
        free(name);
    }
    /* Two definitions of one name (the arms of an #if) go one way. */
    for (int i = 0; i < u->count && !u->bad; i++) {
        Item* it = &u->items[i];
        if (it->static_at == (size_t)-1 || (it->kind != IT_FN && it->kind != IT_PROTO)) continue;
        char* name = item_name(u, it);
        if (!name) { refuse(u, it->start); return; }
        it->shared = ((intptr_t)strmap_get(names, name) & NAME_SHARED) != 0;
        free(name);
    }
}

/* Neighbours stay together, so a module's functions share a unit where they
 * can, and every unit gets about as much C. */
static void choose_units(Units* u, int units) {
    size_t total = 0, at = 0;
    for (int i = 0; i < u->count; i++)
        if (u->items[i].kind == IT_FN && u->items[i].shared)
            total += u->items[i].end - u->items[i].start;
    for (int i = 0; i < u->count; i++) {
        Item* it = &u->items[i];
        if (it->kind != IT_FN || !it->shared) continue;
        it->unit = total ? (int)((double)at / (double)total * units) : 0;
        if (it->unit >= units) it->unit = units - 1;
        at += it->end - it->start;
    }
}

static const char PRELUDE[] =
    "/* Compiled once for each -DAETHER_UNIT=0..%d and linked together, or\n"
    " * without it as one unit (compiler/codegen/c_units.c). */\n"
    "#ifdef AETHER_UNIT\n"
    "#if defined(_WIN32) || defined(__CYGWIN__)\n"
    "#define AETHER_UNIT_FN\n"
    "#else\n"
    "#define AETHER_UNIT_FN __attribute__((visibility(\"hidden\")))\n"
    "#endif\n"
    "#define AETHER_UNIT_INLINE\n"
    "#define AETHER_UNIT_IN(k) (AETHER_UNIT == (k))\n"
    /* A name of its own at the link: `static` kept it apart from the
     * runtime's and a C library's function of the same name. A Windows DLL
     * has no hidden visibility; its linker, told to export every symbol,
     * leaves out the names that begin with __rtti_ (ld, --export-all-symbols). */
    "#if defined(_WIN32) || defined(__CYGWIN__)\n"
    "#define AETHER_UNIT_PREFIX \"__rtti_aeu_\"\n"
    "#else\n"
    "#define AETHER_UNIT_PREFIX \"_aeu_\"\n"
    "#endif\n"
    "#define AETHER_UNIT_STR2(x) #x\n"
    "#define AETHER_UNIT_STR(x) AETHER_UNIT_STR2(x)\n"
    "#define AETHER_UNIT_SYM(name) __asm__(AETHER_UNIT_STR(__USER_LABEL_PREFIX__) AETHER_UNIT_PREFIX #name)\n"
    /* A thread-local on Windows goes under an identifier of its own, not a
     * link name: a GCC with emulated TLS writes the name of the variable's
     * control object, __emutls_v.<name>, from the link name as it keeps it,
     * with a mark in front that the assembler does not take. That object is
     * left out of a DLL's exports by name.
     *
     * The units reach it through a pointer the compiler does not see into.
     * GCC 16 with native TLS expands `&array + offset` of an extern
     * thread-local to the address of the image's template, not of the
     * thread's copy, when it does see the array there. */
    "#if defined(_WIN32) || defined(__CYGWIN__)\n"
    "#define AETHER_UNIT_TLS_RENAMED 1\n"
    "#define AETHER_UNIT_TLS_SYM(name)\n"
    "#define AETHER_UNIT_TLS_HIDE(name) __asm__(\".section .drectve\\n\\t.ascii \\\" -exclude-symbols:__emutls_v.\" AETHER_UNIT_PREFIX #name \"\\\"\\n\\t.text\\n\");\n"
    "#define AETHER_UNIT_TLS_AT(name) static inline __attribute__((always_inline, unused)) "
    "__typeof__(__rtti_aeu_##name)* _aeu_at_##name(void) { "
    "__typeof__(__rtti_aeu_##name)* p = &__rtti_aeu_##name; __asm__(\"\" : \"+r\"(p)); return p; }\n"
    /* The units call an exported callback by its name, and binutils 2.45
     * does not find a weak definition in another object on PE. `ae`
     * makes a DLL's strong for the same reason (#2547). */
    "#ifndef AETHER_WEAK_DEF\n"
    "#define AETHER_WEAK_DEF\n"
    "#endif\n"
    "#else\n"
    "#define AETHER_UNIT_TLS_SYM(name) AETHER_UNIT_SYM(name)\n"
    "#define AETHER_UNIT_TLS_HIDE(name)\n"
    "#endif\n"
    "#else\n"
    "#define AETHER_UNIT_FN static\n"
    "#define AETHER_UNIT_INLINE inline\n"
    "#define AETHER_UNIT_IN(k) 1\n"
    "#define AETHER_UNIT_SYM(name)\n"
    "#endif\n";

/* [from, to), with `static` written as AETHER_UNIT_FN, and `inline` as
 * AETHER_UNIT_INLINE: C gives an inline function with external linkage no
 * definition another unit can call. */
static void put_head(const Units* u, const Item* it, size_t from, size_t to, FILE* out) {
    size_t at = from;
    while (at < to) {
        size_t next = to;
        const char* as = "";
        size_t skip = 0;
        if (it->static_at != (size_t)-1 && it->static_at >= at && it->static_at < next) {
            next = it->static_at; as = "AETHER_UNIT_FN"; skip = strlen("static");
        }
        if (it->inline_at != (size_t)-1 && it->inline_at >= at && it->inline_at < next) {
            next = it->inline_at; as = "AETHER_UNIT_INLINE"; skip = strlen("inline");
        }
        fwrite(u->s + at, 1, next - at, out);
        fputs(as, out);
        at = next + skip;
    }
}

/* The head of an exported function as a declaration: without the macro that
 * makes its definition weak, which would make the reference weak. */
static void put_declared(const Units* u, const Item* it, FILE* out) {
    static const char* const weak[] = {"AETHER_WEAK_DEF", "AETHER_LIB_META_WEAK"};
    size_t from = it->start;
    for (size_t k = 0; k < sizeof(weak) / sizeof(weak[0]); k++) {
        size_t len = strlen(weak[k]);
        if (it->head_end - from > len && memcmp(u->s + from, weak[k], len) == 0 &&
            !is_word(u->s[from + len])) from += len;
    }
    fwrite(u->s + from, 1, back_blank(u->s, from, it->head_end) - from, out);
}

static void put_function(const Units* u, const Item* it, FILE* out) {
    int is_static = it->static_at != (size_t)-1;
    if (is_static) {
        /* The declaration carries the link name, which a definition may not. */
        put_head(u, it, it->start, back_blank(u->s, it->start, it->head_end), out);
        fprintf(out, " AETHER_UNIT_SYM(%.*s);\n", (int)it->name_len, u->s + it->name_at);
    }
    fprintf(out, "#if AETHER_UNIT_IN(%d)\n", it->unit);
    if (is_static) put_head(u, it, it->start, it->end, out);
    else fwrite(u->s + it->start, 1, it->end - it->start, out);
    if (!is_static) {
        fputs("\n#else\n", out);
        put_declared(u, it, out);
        fputc(';', out);
    }
    fputs("\n#endif", out);
}

/* Is the variable a thread-local? _AE_CTX_TLS and AETHER_TLS are the
 * generator's and the runtime's spellings of it. */
static int is_thread_local(const Units* u, const Item* it) {
    static const char* const words[] = {"_AE_CTX_TLS", "AETHER_TLS", "__thread", "_Thread_local"};
    for (size_t i = it->start; i < it->head_end;) {
        if (!is_word(u->s[i])) { i++; continue; }
        size_t e = i;
        while (e < it->head_end && is_word(u->s[e])) e++;
        for (size_t k = 0; k < sizeof(words) / sizeof(words[0]); k++)
            if (word_is(u->s, i, e - i, words[k])) return 1;
        i = e;
    }
    return 0;
}

static void put_data(const Units* u, const Item* it, FILE* out) {
    int is_static = it->static_at != (size_t)-1;
    size_t from = it->start;
    int len = (int)it->name_len;
    const char* name = u->s + it->name_at;
    int is_tls = is_static && is_thread_local(u, it);
    const char* sym = is_tls ? "AETHER_UNIT_TLS_SYM" : "AETHER_UNIT_SYM";
    if (is_tls)
        fprintf(out, "#ifdef AETHER_UNIT_TLS_RENAMED\n#define %.*s __rtti_aeu_%.*s\n#endif\n",
                len, name, len, name);
    fputs("#if AETHER_UNIT_IN(0)\n", out);
    if (is_static) {
        /* Its link name goes on a declaration ahead of it too, but only in a
         * unit: `extern` and then `static` is no C. */
        fputs("#ifdef AETHER_UNIT\nextern ", out);
        put_head(u, it, from, back_blank(u->s, from, it->head_end), out);
        fprintf(out, " %s(%.*s);\n", sym, len, name);
        if (is_tls) fprintf(out, "AETHER_UNIT_TLS_HIDE(%.*s)\n", len, name);
        fputs("#endif\n", out);
        put_head(u, it, from, it->end, out);
    } else {
        fwrite(u->s + from, 1, it->end - from, out);
    }
    fputs("\n#else\nextern ", out);
    if (is_static) put_head(u, it, from, back_blank(u->s, from, it->head_end), out);
    else fwrite(u->s + from, 1, back_blank(u->s, from, it->head_end) - from, out);
    if (is_static) fprintf(out, " %s(%.*s)", sym, len, name);
    fputs(";\n#endif", out);
    if (is_tls)
        fprintf(out, "\n#ifdef AETHER_UNIT_TLS_RENAMED\n#undef %.*s\nAETHER_UNIT_TLS_AT(%.*s)\n"
                     "#define %.*s (*_aeu_at_%.*s())\n#endif",
                len, name, len, name, len, name, len, name);
}

static void put_all(const Units* u, int units, FILE* out) {
    /* `ae` reads directives from the comment lines the file begins with, so
     * those stay first, and the mark is the last of them. */
    size_t at = 0;
    while (at + 1 < u->n && u->s[at] == '/' && u->s[at + 1] == '/') {
        while (at < u->n && u->s[at] != '\n') at++;
        if (at < u->n) at++;
    }
    fwrite(u->s, 1, at, out);
    fprintf(out, C_UNITS_MARK "%d\n", units);
    fprintf(out, PRELUDE, units - 1);
    for (int i = 0; i < u->count; i++) {
        const Item* it = &u->items[i];
        if (it->start < at) continue;
        fwrite(u->s + at, 1, it->start - at, out);
        /* What the pass adds takes lines of its own, so it starts one. */
        if (it->shared && it->start > 0 && u->s[it->start - 1] != '\n') fputc('\n', out);
        if (it->shared && it->kind == IT_FN) put_function(u, it, out);
        else if (it->shared && it->kind == IT_DATA) put_data(u, it, out);
        else if (it->shared && it->kind == IT_PROTO) {
            put_head(u, it, it->start, it->head_end, out);
            fprintf(out, " AETHER_UNIT_SYM(%.*s);", (int)it->name_len, u->s + it->name_at);
        } else fwrite(u->s + it->start, 1, it->end - it->start, out);
        at = it->end;
        if (it->shared && at < u->n && u->s[at] != '\n') fputc('\n', out);
    }
    fwrite(u->s + at, 1, u->n - at, out);
}

static char* read_file(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    char* s = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        rewind(f);
        if (size >= 0 && (s = malloc((size_t)size + 1)) != NULL) {
            *n = fread(s, 1, (size_t)size, f);
            if (*n != (size_t)size) { free(s); s = NULL; }
            else s[*n] = '\0';
        }
    }
    fclose(f);
    return s;
}

int c_units_divide(const char* path, int units, int* line) {
    *line = 0;
    if (units < 2) return 0;
    Units u;
    memset(&u, 0, sizeof(u));
    char* text = read_file(path, &u.n);
    if (!text) return 0;
    u.s = text;
    read_items(&u);

    StrMap names;
    strmap_init(&names);
    for (int i = 0; i < u.count && !u.bad; i++) {
        if (u.items[i].kind != IT_FN && u.items[i].kind != IT_DATA) continue;
        char* name = item_name(&u, &u.items[i]);
        if (!name) { refuse(&u, 0); break; }
        strmap_put(&names, name, (void*)(intptr_t)KNOWN);
        free(name);
    }
    if (!u.bad) read_uses(&u, &names);
    if (!u.bad) choose_shared(&u, &names);
    strmap_free(&names);

    int done = 0;
    if (u.bad) {
        *line = 1;
        for (size_t i = 0; i < u.bad_at; i++) *line += text[i] == '\n';
    } else {
        choose_units(&u, units);
        /* Beside the file and then over it, so a write that fails leaves the
         * program as it was. */
        size_t len = strlen(path) + sizeof(".units");
        char* beside = malloc(len);
        if (beside) {
            snprintf(beside, len, "%s.units", path);
            FILE* out = fopen(beside, "wb");
            if (out) {
                put_all(&u, units, out);
                int failed = ferror(out);
                if (fclose(out) != 0) failed = 1;
                if (!failed) {
                    remove(path);       /* Windows renames over nothing */
                    done = rename(beside, path) == 0;
                }
                if (!done) remove(beside);
            }
            free(beside);
        }
    }
    free(u.items);
    free(text);
    return done;
}
