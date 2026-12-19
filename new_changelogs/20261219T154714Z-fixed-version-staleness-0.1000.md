- **The `version_staleness` test failed from 0.1000.0 on.** Its check that
  versions compare numerically hard-coded 0.1000.0 as a newer release, which
  stopped being true when 0.1000.0 shipped. The probe is now derived from the
  current version: a newer one that sorts lower as a string when the minor
  starts with 2 to 9, and an older one that sorts higher when it starts with 1.
  A string compare in `ae` still fails it.
