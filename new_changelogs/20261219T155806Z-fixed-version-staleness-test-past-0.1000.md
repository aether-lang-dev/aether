- The `version_staleness` test no longer fails now that Aether's version is past
  0.1000.0. It seeded `0.1000.0` as the newer release to show the compare is
  numeric; it now derives that release from the current version (a minor of 1
  and one more digit, so newer as a number and lower as a string).
