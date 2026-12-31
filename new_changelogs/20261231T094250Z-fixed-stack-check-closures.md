- **`--stack-check` covers a closure's body.** One that called itself without
  end still ended the program with a segmentation fault; it now panics with
  "stack exhausted in the closure at app.ae:12", which `try` catches.
