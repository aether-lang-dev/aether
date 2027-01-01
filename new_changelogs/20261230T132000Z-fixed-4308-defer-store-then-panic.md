- **What a `defer` stored stands when it panics while a panic unwinds**
  (#4308). The store into an outer variable was lost, and a slice it had
  replaced was released twice, which corrupted the heap.
