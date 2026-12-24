- **Windows release zips carry the UTF-8 manifest.** `ae build` links
  `lib/aether_manifest.o` into every program so it reads its UTF-8 strings
  as UTF-8, but the release archive left the object out (install.sh copied
  it; the release staging did not). Programs built with a release ran in
  the machine's legacy code page: a file called `café.txt` could not be
  opened, and one made came out with another name.
  `make test-release-archive` now fails when the object is missing.
