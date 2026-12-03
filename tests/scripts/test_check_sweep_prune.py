#!/usr/bin/env python3
"""Unit tests for check_sweep_prune.py's rule that a file the bulk sweep
builds alone can be built alone."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check_sweep_prune as c  # noqa: E402

EXPECT_ERROR = '''expect_error() {
    out=$( cd "$SCRIPT_DIR" && "$AE" build "$1" -o "$TMP/x" 2>&1 )
    rc=$?
    if [ "$rc" -eq 0 ] || ! printf '%s\\n' "$out" | grep -qF -- "$2"; then
        echo "  [FAIL] x: $1 should fail"
        fail=1
    fi
}
'''


def names(script, local, toml=''):
    return [n for n, _ in c.standalone_blockers(script, local, toml)]


class BuiltOnlyWithExtra(unittest.TestCase):
    def test_a_file_built_with_extra_alone_is_flagged(self):
        script = ('"$AE" build "$SCRIPT_DIR/fanout.ae" -o "$TMP/f" \\\n'
                  '    --extra "$SCRIPT_DIR/one_cpu.c" > "$TMP/log" 2>&1\n')
        self.assertEqual(names(script, ['fanout.ae']), ['fanout.ae'])

    def test_a_file_also_built_without_extra_builds_alone(self):
        script = ('"$AE" build "$SCRIPT_DIR/prog.ae" -o "$TMP/p"\n'
                  '"$AE" build "$SCRIPT_DIR/prog.ae" --extra "$ROOT/x.c" -o "$TMP/q"\n')
        self.assertEqual(names(script, ['prog.ae']), [])

    def test_a_comment_is_not_a_build(self):
        self.assertEqual(names('# build fanout.ae --extra x.c\n', ['fanout.ae']), [])


class TomlExtraSources(unittest.TestCase):
    def test_a_bin_of_a_toml_with_extra_sources_is_flagged(self):
        toml = '[[bin]]\nname = "probe"\npath = "probe.ae"\n\nextra_sources = ["pair.c"]\n'
        self.assertEqual(names('', ['probe.ae', 'other.ae'], toml), ['probe.ae'])

    def test_a_toml_without_extra_sources_is_not(self):
        toml = '[[bin]]\nname = "probe"\npath = "probe.ae"\n'
        self.assertEqual(names('', ['probe.ae'], toml), [])


class ExpectedRefusals(unittest.TestCase):
    def test_a_file_handed_to_a_refusal_helper_is_flagged(self):
        script = EXPECT_ERROR + 'expect_error missing.ae 3 "no type"\nexpect_error gone.ae "x"\n'
        self.assertEqual(names(script, ['missing.ae', 'main.ae']), ['missing.ae'])

    def test_a_helper_that_expects_success_is_not_a_refusal(self):
        script = '''expect_run() {
    out=$( "$AE" run "$1" 2>&1 )
    rc=$?
    if [ "$rc" -ne 0 ]; then fail=1; fi
}
expect_run main.ae
'''
        self.assertEqual(names(script, ['main.ae']), [])

    def test_a_file_written_by_the_script_is_not_the_directory_s(self):
        script = EXPECT_ERROR + 'expect_error literal.ae "Field"\n'
        self.assertEqual(names(script, []), [])


if __name__ == "__main__":
    unittest.main()
