# std.spec

A BDD test framework: `describe`, `it`, hooks, assertions and structured
reports.

Aether's own `std` modules test themselves with it (every `std/<mod>/test_*.ae`
is a `std.spec` suite), so the framework is exercised by the same runs that
exercise the library.

A suite, and what it prints, a tick per passing case and a summary:

```aether,run
import std.spec

main() {
    fw = spec.init()

    spec.describe(fw, "arithmetic") {
        spec.it("adds") callback {
            spec.assert_eq(2 + 2, 4, "2+2")
        }
        spec.it("multiplies") callback {
            spec.assert_eq(3 * 3, 9, "3*3")
        }
    }

    return spec.run_summary(fw)
}
```
```output
arithmetic
    ✓ adds
    ✓ multiplies

  2 passing
```

On a terminal the ticks are green, a cross red and a skip yellow. Into a
pipe or a file the output is plain text, as above; `NO_COLOR` (set and not
empty) turns the colour off on a terminal too, and `FORCE_COLOR` turns it on
for a pipe that renders it, `NO_COLOR` winning when both are set.

`run_summary` **returns** the verdict (`0` all-green, `1` if anything failed),
and you should `return` it from `main()`. A bare `main()` takes no return
annotation (`main() -> int` is a parse error) and its return value becomes the
process exit status, so the suite works as a test binary with no extra wiring.

**Return it.** A failing suite whose `main()` drops the value still exits 1:
`run_summary` notes the failure with the runtime, and a `main()` that would
exit 0 exits 1 instead (it used to fall through and exit 0, a failing suite
reported green). A status `main()` returns or exits with itself is kept, so
returning the verdict remains the way to say it. If you have cleanup to do
after the run, keep the verdict and return it last:

```aether,fragment
_rc = spec.run_summary(fw)
arena.destroy(ar)
return _rc
```

It used to `exit(1)` on failure instead of returning, which skipped exactly
that cleanup on exactly the runs where a leaked arena or an orphaned listener
does the most damage.

## Assertions

`assert_eq` takes `int`. **Use `assert_eq_long` for anything wider than 32
bits**: a `mem.get_long`, a u64 accessor, an IEEE 754 bit pattern. Narrowing
at the call boundary is not merely a wrong comparison: it has aborted the
process on Windows while passing on Linux, where both truncated halves happened
to agree.

Floats are compared within an absolute tolerance, and the failure says all
three numbers:

```aether,fragment
spec.assert_near(paid, 300.0, 0.001, "paid")   // paid: expected 300 (within 0.001), got 300.5
spec.expect_float(hours).to_be_near(7.5, 0.01)
```

`float` is a C `double`, so `assert_near` serves `f32` values too. A NaN is
never near anything, an infinity is near itself, and a negative tolerance is
reported as a mistake in the test.

The message is optional on every `assert_*`. Left out, the failure line names
the running case, so a case need not repeat its own description:

```aether,fragment
spec.it("150 grain go in") callback {
    spec.assert_eq(took, 150)        // FAIL: 150 grain go in: expected 150, got 149
}
```

Give one when a case makes several checks and the line should say which.

For the `(value, err)` convention that runs through `std`, the failure-path
matchers print the error rather than discarding it:

```aether,fragment
value, err = thing.parse(input)
spec.assert_ok(err, "parse should accept good input")
spec.assert_err(err, "parse should reject bad input")
spec.assert_err_contains(err, "unexpected token", "and should say why")
```

`assert_ok` is worth reaching for even when a call "obviously" succeeds: it is
the assertion that catches the day it stops.

## Hooks

`before_each()` takes **no argument**: the context is injected by the
trailing-block mechanism. Passing `fw` explicitly registers the hook on the
framework root instead of the enclosing `describe`, which silently means it
never runs between the cases you meant it for.

## Skips

`it_when`, `skip_it` and `skip_all_if` mark a case as not-run rather than
passing it silently. Skips are always reported when non-zero, so a run that
skipped everything cannot be mistaken for a run that passed everything.

## Known limitation

Sandbox grants are ignored inside a `describe` block (#1704), so `std.spec`
cannot currently test sandboxed behaviour.

## Exports

`init`, `describe`, `it`, `it_within`, `it_when`, `skip_it`, `skip_all_if`,
`before_each`, `after_each`, `fail`, `assert_true`, `assert_false`,
`assert_eq`, `assert_eq_long`, `assert_near`, `assert_str_eq`, `assert_str_eq_diff`,
`assert_not_eq`, `assert_gt`, `assert_contains`, `assert_null`,
`assert_not_null`, `assert_ok`, `assert_err`, `assert_err_contains`,
`expect_elapsed_under`, the fluent `expect_int` / `expect_str` / `expect_float` facade, and
`run_summary`.
