- **`ae init` writes its files with LF line endings on Windows too.** It
  opened them in text mode, so on Windows the starter `src/main.ae` had
  CRLF line endings and `ae fmt --check` refused the program `ae init` had
  just written.
