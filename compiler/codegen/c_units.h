#ifndef AETHER_C_UNITS_H
#define AETHER_C_UNITS_H

/* The most units a program is divided into. */
#define C_UNITS_MAX 64

/* The last of the `//` lines the file begins with, the number of units after
 * it. */
#define C_UNITS_MARK "// aether-units: "

/* Rewrites the generated C at `path` so that it can be compiled as `units`
 * units, each with its own -DAETHER_UNIT=0..units-1, and linked together
 * (#4174). C_UNITS_MARK then says so in the file. Returns 1 when done. Returns 0 with the file as it was when it
 * cannot be: `*line` is the line of the C the pass does not divide, or 0 when
 * the file could not be read or written. */
int c_units_divide(const char* path, int units, int* line);

#endif
