- **The macOS leak gate selects each shard once.**
  Workers no longer rescan the entire suite for every test. The gate now
  fails if a worker result is missing, the leak tool fails or its summary
  is missing or ambiguous. The two shards keep the same coverage and
  per-program timeouts.
