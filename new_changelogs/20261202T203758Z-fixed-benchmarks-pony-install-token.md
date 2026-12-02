- **The cross-language benchmark job installs Pony with the job's token.**
  Since ponyup 0.17.0 the release lookup goes through the GitHub API, and
  anonymously it shares 60 requests an hour with every job on the runner's
  address; a full run failed on a 403 there. The install step now passes
  the job's read-only `GITHUB_TOKEN`, as ponyup documents.
