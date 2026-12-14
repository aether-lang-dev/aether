- **A parameter, message field or actor `state` named twice is a compile
  error (#4058).** Each reached the generated C, where only the C compiler
  objected ("redefinition of parameter", "duplicate member"). The second now
  gets E0400 naming the first.
