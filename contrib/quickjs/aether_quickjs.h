/* contrib/quickjs: the C side, for C that works on the engine's own values.
 *
 * Aether code holds handles and never a JSValue (aether_quickjs.c says why).
 * A program that needs the engine's values directly, in C linked into the
 * same program (a native fast path for a hot JavaScript function, say),
 * includes this beside the amalgamation's header:
 *
 *     #include "amalgamation/quickjs.h"
 *     #include "aether_quickjs.h"
 *
 * Everything here is compiled in aether_quickjs.c, in the engine's own
 * translation unit, because it reads quickjs-ng structures that are private
 * to it. None of it runs JavaScript, so none of it can be observed by a
 * script: no getter, setter or proxy trap runs, nothing throws.
 */
#ifndef AETHER_QUICKJS_H
#define AETHER_QUICKJS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- raw host functions ---------------------------------------------- */

/* A host function called with the engine's own values, as quickjs-ng calls
 * a C function, and with the data pointer it was made with. It returns a
 * new reference, or JS_EXCEPTION with an exception thrown. */
typedef JSValue (*AeQjsRawFn)(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, void *data);
/* Called once when the runtime is disposed, before its context is freed
 * (so it may still free the JSValues and atoms it holds), with the data. */
typedef void (*AeQjsRawFinalizer)(JSContext *ctx, void *data);

/* The runtime's one context (q is contrib.quickjs's runtime, quickjs.runtime's
 * result). */
JSContext *qjs_context(void *q);
/* A function named `name` (its bytes and length) that calls fn(ctx, this,
 * argc, argv, data); its handle, or -1. fin (may be NULL) is called with
 * data when the runtime is disposed. */
int qjs_raw_function_c(void *q, const char *name, size_t name_len, int arity, AeQjsRawFn fn, void *data,
                       AeQjsRawFinalizer fin);

/* ---- storage, read without running anything --------------------------- */

/* A plain Array's own element storage (class Array or a subclass), when the
 * engine keeps it as a dense C array: every element an ordinary writable
 * data property, no hole, no accessor, not frozen or sealed. True with
 * *arrpp and *countp set; false for anything else (a proxy, a typed array,
 * arguments, a sparse or holey array). *countp is the elements stored,
 * which can be fewer than the array's length (`a.length = 10` on a fast
 * array of two keeps it fast: the rest are holes, which a script reads
 * through the prototype). The storage is the array's until JavaScript next
 * runs. */
bool JS_GetFastArray(JSContext *ctx, JSValueConst obj, JSValue **arrpp, uint32_t *countp);

/* A typed array's own storage: true with *pp its first element, *countp its
 * length in elements, *typep its JSTypedArrayEnum and *writablep 0 when its
 * buffer is immutable; false, never throwing, for anything that is not a
 * typed array (a DataView is not one here) or one whose buffer is detached,
 * shared or the view out of bounds. The storage is the array's until
 * JavaScript next runs. */
bool JS_GetTypedArrayData(JSContext *ctx, JSValueConst obj, void **pp, uint32_t *countp, int *typep,
                          int *writablep);

/* An ordinary object's own data property, read from its shape: 1 with *out
 * (a new reference), 0 when there is no such own property or it is an
 * accessor, -1 when the caller must ask the slow way (JS_GetOwnProperty):
 * an exotic object, a module or global binding, a lazily made built-in. */
int JS_GetOwnDataPropertyFast(JSContext *ctx, JSValueConst obj, JSAtom prop, JSValue *out);
/* The same, and whether the property is writable (*writablep). */
int JS_GetOwnWritableDataPropertyFast(JSContext *ctx, JSValueConst obj, JSAtom prop, JSValue *out,
                                      int *writablep);
/* A lookup of prop the way a method call finds it, along a prototype chain
 * of ordinary objects: 1 with *out (a new reference) for an ordinary data
 * property, 0 for an accessor or nothing anywhere on the chain, -1 when the
 * caller must walk the slow way (an exotic object on the way). */
int JS_LookupDataPropertyFast(JSContext *ctx, JSValueConst obj, JSAtom prop, JSValue *out);
/* 1 when `obj.prop` finds nothing: no own property of any kind on obj or
 * along its prototype chain, every object on it ordinary (not exotic, not a
 * proxy); 0 otherwise. */
int JS_LookupAbsentFast(JSContext *ctx, JSValueConst obj, JSAtom prop);
/* Whether the string v is exactly these n 8-bit characters, without
 * flattening or copying it: 1 yes, 0 no, -1 ask the slow way (not a flat
 * string). */
int JS_StringIsLatin1(JSValueConst v, const char *s, size_t n);

/* ---- functions and the global scope ----------------------------------- */

/* 1 when fn is an ordinary bytecode function made from the function named
 * `name` whose code is in parent's own code (one of the functions parent's
 * bytecode creates), so it runs exactly that source; 0 otherwise. parent is
 * an ordinary bytecode function too (a class is its constructor). */
int JS_IsClosureOf(JSContext *ctx, JSValueConst fn, JSValueConst parent, JSAtom name);
/* The value closure fn's captured variable `var` holds now: 1 with *out (a
 * new reference); 0 when fn is not an ordinary bytecode function, captured
 * no variable of that name, or it is not yet initialised. */
int JS_GetClosureVar(JSContext *ctx, JSValueConst fn, JSAtom var, JSValue *out);
/* 1 when a global let, const or class of this name exists (it shadows the
 * global object's property for code that names it); 0 otherwise. */
int JS_GlobalLexicalHas(JSContext *ctx, JSAtom name);

#endif
