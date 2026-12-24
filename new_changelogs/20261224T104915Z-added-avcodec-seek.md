- **`contrib.avcodec` seeks.** `seek` and `duration_ms` move a decoder
  within a file; it decoded forward from the start only. And frames the
  decoder holds back until the end of a file now carry their own times in
  `pts_ms`.
