#ifndef A_ONLY
#error "module amod's @cflags did not reach its own @source"
#endif
int a_val(void) { return A_ONLY; }
