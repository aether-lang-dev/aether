- **The TCP listener test checks the program's output separately from its build.**
  Compiler diagnostics could add blank lines to a correct Windows result.
  The test now checks both exit codes and rejects unexpected program output.
