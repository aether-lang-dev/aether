/* C calls the program's function by its name, with the type it declares. */
int fib(int n);
int c_fib(int n);
int c_fib(int n) { return fib(n); }
