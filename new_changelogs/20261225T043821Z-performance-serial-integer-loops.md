- **On x86-64 with GCC, some integer loops have fewer dependent operations.**
  The compiler can split a multiply and add into an independent shift and
  subtraction, and shorten the calculation of a signed remainder when one
  iteration uses the previous result. It reads all digits of long, zero-padded
  integer constants when deciding whether to use these operations.
