#ifdef A_ONLY
#error "module amod's @cflags reached module bmod's @source"
#endif
int b_val(void) { return 2; }
