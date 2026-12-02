- **`xml.pretty` no longer reads past the end of its input.** It found the
  end of a comment, a processing instruction and a CDATA section with
  `strstr`, which looks for a NUL the input need not have: a document ending
  in one of them (`<a/><!-- tail -->`) was read beyond its last byte. The
  fuzz target found it; its two reproducers are now seeds in the XML corpus.
