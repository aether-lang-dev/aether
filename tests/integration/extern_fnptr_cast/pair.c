/* #3951 fixture: a C function whose prototype the Aether program declares
 * (no header owns it), taking a function pointer over `void*`. */
int pair_apply(void* a, void* b, int (*f)(void*, void*)) {
    return f(a, b);
}
