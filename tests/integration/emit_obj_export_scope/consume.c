/* emit_obj_export_scope: links a.o and b.o, built with --emit=obj and one
 * --export each, into one program. Each object's own helper must be the one
 * its export calls. */
#include <stdio.h>
extern int alpha(int);
extern int beta(int);
int main(void) {
    int a = alpha(1), b = beta(1);
    if (a != 4 || b != 303) { printf("alpha(1)=%d beta(1)=%d, want 4 and 303\n", a, b); return 1; }
    printf("ok\n");
    return 0;
}
