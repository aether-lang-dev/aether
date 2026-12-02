/* contrib/quickjs/test_quickjs_raw.ae's C: raw host functions
 * (aether_quickjs.h) that report what the engine readers say about the
 * values a script hands them, so the test holds each reader to real
 * JavaScript values: dense, holey, frozen and proxied arrays, typed arrays
 * on detached, shared, resizable and immutable buffers, accessors, closures
 * and global lexicals. None of the readers may run a getter or a trap:
 * the script counts the ones that ran. */
#include "../../../contrib/quickjs/amalgamation/quickjs.h"
#include "../../../contrib/quickjs/aether_quickjs.h"
#include <stdio.h>
#include <string.h>

static int fins_;
static int data_seen_;

static JSValue str_(JSContext *ctx, const char *s) { return JS_NewString(ctx, s); }

/* fast(x): "fast N <sum>" for a fast Array of numbers, "fast N" for one
 * holding other values, else "no". */
static JSValue fast_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val;
    if (data == &data_seen_) data_seen_++;
    JSValue *v; uint32_t n;
    char buf[96];
    if (argc < 1 || !JS_GetFastArray(ctx, argv[0], &v, &n)) return str_(ctx, "no");
    double sum = 0;
    int nums = 1;
    for (uint32_t i = 0; i < n; i++) {
        int t = JS_VALUE_GET_TAG(v[i]);
        if (t == JS_TAG_INT) sum += JS_VALUE_GET_INT(v[i]);
        else if (JS_TAG_IS_FLOAT64(t)) sum += JS_VALUE_GET_FLOAT64(v[i]);
        else nums = 0;
    }
    if (nums) snprintf(buf, sizeof buf, "fast %u %g", n, sum);
    else snprintf(buf, sizeof buf, "fast %u", n);
    return str_(ctx, buf);
}

/* ta(x): "ta <type> <count> <writable> <first element as bytes' sum>" or "no". */
static JSValue ta_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    void *p; uint32_t n; int type, w;
    char buf[96];
    if (argc < 1 || !JS_GetTypedArrayData(ctx, argv[0], &p, &n, &type, &w)) return str_(ctx, "no");
    snprintf(buf, sizeof buf, "ta %d %u %d", type, n, w);
    return str_(ctx, buf);
}

/* own(obj, name): "1 <value>" / "0" / "-1", JS_GetOwnWritableDataPropertyFast's
 * answer, the value as a number and whether writable ("w"). */
static JSValue own_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    if (argc < 2) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[1]);
    if (!name) return JS_EXCEPTION;
    JSAtom a = JS_NewAtom(ctx, name);
    JS_FreeCString(ctx, name);
    JSValue out; int w = 0;
    int r = JS_GetOwnWritableDataPropertyFast(ctx, argv[0], a, &out, &w);
    JSValue out2;
    int r2 = JS_GetOwnDataPropertyFast(ctx, argv[0], a, &out2);
    JS_FreeAtom(ctx, a);
    char buf[96];
    if (r2 == 1) JS_FreeValue(ctx, out2);
    if (r != r2) return str_(ctx, "the two readers disagree");
    if (r != 1) { snprintf(buf, sizeof buf, "%d", r); return str_(ctx, buf); }
    double d = 0;
    if (JS_IsNumber(out)) JS_ToFloat64(ctx, &d, out);
    JS_FreeValue(ctx, out);
    snprintf(buf, sizeof buf, "1 %g%s", d, w ? " w" : "");
    return str_(ctx, buf);
}

/* lookup(obj, name): "1 <value>" / "0" / "-1"; absent(obj, name): 1 or 0. */
static JSValue lookup_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    if (argc < 2) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[1]);
    if (!name) return JS_EXCEPTION;
    JSAtom a = JS_NewAtom(ctx, name);
    JS_FreeCString(ctx, name);
    JSValue out;
    int r = JS_LookupDataPropertyFast(ctx, argv[0], a, &out);
    int ab = JS_LookupAbsentFast(ctx, argv[0], a);
    JS_FreeAtom(ctx, a);
    char buf[96];
    double d = 0;
    if (r == 1) {
        if (JS_IsNumber(out)) JS_ToFloat64(ctx, &d, out);
        JS_FreeValue(ctx, out);
        snprintf(buf, sizeof buf, "1 %g absent %d", d, ab);
    } else snprintf(buf, sizeof buf, "%d absent %d", r, ab);
    return str_(ctx, buf);
}

/* latin1(s, t): JS_StringIsLatin1(s, t's bytes). */
static JSValue latin1_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    if (argc < 2) return JS_UNDEFINED;
    size_t n;
    const char *t = JS_ToCStringLen(ctx, &n, argv[1]);
    if (!t) return JS_EXCEPTION;
    int r = JS_StringIsLatin1(argv[0], t, n);
    JS_FreeCString(ctx, t);
    return JS_NewInt32(ctx, r);
}

/* closure(fn, parent, name, var): "<IsClosureOf> <GetClosureVar> <var's value>". */
static JSValue closure_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    if (argc < 4) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[2]);
    const char *var = JS_ToCString(ctx, argv[3]);
    if (!name || !var) { JS_FreeCString(ctx, name); JS_FreeCString(ctx, var); return JS_EXCEPTION; }
    JSAtom an = JS_NewAtom(ctx, name), av = JS_NewAtom(ctx, var);
    JS_FreeCString(ctx, name); JS_FreeCString(ctx, var);
    int c = JS_IsClosureOf(ctx, argv[0], argv[1], an);
    JSValue out;
    int g = JS_GetClosureVar(ctx, argv[0], av, &out);
    double d = -1;
    if (g == 1) {
        if (JS_IsNumber(out)) JS_ToFloat64(ctx, &d, out);
        JS_FreeValue(ctx, out);
    }
    JS_FreeAtom(ctx, an); JS_FreeAtom(ctx, av);
    char buf[64];
    snprintf(buf, sizeof buf, "%d %d %g", c, g, d);
    return str_(ctx, buf);
}

/* lexical(name): JS_GlobalLexicalHas. */
static JSValue lexical_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)data;
    if (argc < 1) return JS_UNDEFINED;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_EXCEPTION;
    JSAtom a = JS_NewAtom(ctx, name);
    JS_FreeCString(ctx, name);
    int r = JS_GlobalLexicalHas(ctx, a);
    JS_FreeAtom(ctx, a);
    return JS_NewInt32(ctx, r);
}

/* thrower(): a raw function that throws, as the engine's C functions do. */
static JSValue thrower_(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data) {
    (void)this_val; (void)argc; (void)argv; (void)data;
    return JS_ThrowRangeError(ctx, "raw thrower");
}

static void fin_(JSContext *ctx, void *data) {
    (void)data;
    if (ctx) fins_++;
}

void *raw_test_fast(void) { return (void *)fast_; }
void *raw_test_ta(void) { return (void *)ta_; }
void *raw_test_own(void) { return (void *)own_; }
void *raw_test_lookup(void) { return (void *)lookup_; }
void *raw_test_latin1(void) { return (void *)latin1_; }
void *raw_test_closure(void) { return (void *)closure_; }
void *raw_test_lexical(void) { return (void *)lexical_; }
void *raw_test_thrower(void) { return (void *)thrower_; }
void *raw_test_fin(void) { return (void *)fin_; }
void *raw_test_data(void) { return &data_seen_; }
int raw_test_fins(void) { return fins_; }
int raw_test_data_seen(void) { return data_seen_; }
/* The context contrib.quickjs hands C is the one its functions run on. */
int raw_test_same_context(void *q) { return qjs_context(q) != NULL && JS_GetContextOpaque(qjs_context(q)) == q; }
