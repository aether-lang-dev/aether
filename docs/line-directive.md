# `#line`: generated Aether that reports the file it came from

A tool that writes Aether for someone else's source has a problem C tools
solved long ago. aeb, for one, compiles a build file the user wrote
(`app/.build.ae`) by rewriting it into `target/_aeb/app__D_build_D_ae.ae`:
it adds imports at the top and a `seal except` line in each function, then
runs `aetherc` on the copy. An error in the user's line 5 came back as

```
error[E0303]: 'no_such_fn' is not exported from module 'string'
  --> /…/target/_aeb/app__D_build_D_ae.ae:19:19
```

a line the user never wrote, in a file they never opened. C's answer, which
yacc, bison, m4 and every preprocessor use, is a directive in the generated
text saying where the text came from. Aether has the same one:

```
#line N "file"
```

The line after the directive is line `N` of `file`, and the lines after that
count up from there until the next directive.

## Rules

- The directive stands alone on its line. Blanks may precede it; nothing but
  blanks may follow it.
- `N` is a whole number from 1. `file` is a non-empty quoted string, with
  `\"` and `\\` for a quote and a backslash. It is a name to show, not a
  file to open: no path is resolved, and the file need not exist.
- `#line N`, without a file, keeps the file the previous directive named (the
  file being read when there was none).
- Only the text between tokens is read for directives: a `#line` inside a
  string, a heredoc, a comment or an interpolation is text.
- A line that starts `#line` and is not a directive is an error at it
  (`E0100: malformed #line directive: ...`).
- A file with no directive compiles exactly as it always did.

## What follows the map, and what does not

Mapped:

- every error and warning: the `-->` location and the line number in the
  excerpt's gutter. Columns are not changed; a generator that keeps each
  line's text as it was keeps its columns right too.
- the `#line` directives in the generated C, so a C compiler's diagnostic, a
  debugger's breakpoint and `gcov` land on the mapped file and line.
  `--file-prefix-map` applies to the mapped name, as to any other.
- `__LINE__` and `__FILE__`, written in place or as a default argument (which
  takes the call's line and file).

Not mapped, because they are about what the compiler READ:

- the excerpt's text under a diagnostic is the line of the file read. Where
  the generator kept the line as the user wrote it, that is the same text.
- `--emit-deps` records the file read (the generated copy), never the name a
  directive gives, so a build cache keyed on it keys on the bytes compiled.
- a module's compiled artifact (`.aea`) is not used for a source that has a
  directive: the map is made while the source is lexed.

## Using it from a generator

aeb's shape: imports first, then the user's text from its first line, and
after each line it inserts, a directive giving the user's next line its own
number again:

```
import aeb.cap                       // added
import std.os                        // added
#line 1 "app/.build.ae"
import bldr
aeb_main(cap: ptr) {
    seal except bldr, os             // added
#line 3 "app/.build.ae"
    bldr.build() {
        x = string.no_such_fn("a")   // reported at app/.build.ae:5
    }
}
```

The inserted line is counted in the region before the directive that
follows it, so a diagnostic about it names the user's neighbouring line,
which is the nearest place in the user's file to look.

A generator that supports older compilers feature-detects: an `aetherc`
without directives refuses `#line` as an unexpected character (E0100).
`#line` arrived in the release after 0.959.0.
