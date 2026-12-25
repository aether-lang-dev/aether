- **The TCP timeout test checks the probe output separately from the build.**
  Compiler diagnostics could add blank lines to a passing Windows result.
  A failed build or probe now fails the test even if its output looks correct.
