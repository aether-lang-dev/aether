- **The cross-language benchmark job no longer fails on a download limit.**
  Since ponyup 0.17.0 the Pony release lookup goes through the GitHub API,
  and anonymously it shares 60 requests an hour with every job on the
  runner's address; the install step now passes the job's read-only
  `GITHUB_TOKEN`, as ponyup documents. sbt fetched itself and Scala from
  Maven Central on every run, and Central answers a busy shared address
  with HTTP 429; setup-java now caches sbt's downloads between runs.
