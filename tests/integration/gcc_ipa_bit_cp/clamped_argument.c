/* #4111 reduced. GCC 15 and 16 at -O2 and -Os: `clamped` is called with 2 and
 * with 1, and the known bits of `s` after the clamp are those of the 1 alone,
 * so `leaf` is given 1 from both. Fully defined C. Prints "40 20" when right.
 * noinline stands in for a function too large to inline. */
#include <stdio.h>
static __attribute__((noinline)) int leaf(int n) { return n * 10; }
static __attribute__((noinline)) int clamped(int segments) {
    int s = segments;
    if (s < 1) s = 1;
    return leaf(s) + leaf(s);
}
int main(void) {
    int a = clamped(2);
    int b = clamped(1);
    printf("%d %d\n", a, b);
    return 0;
}
