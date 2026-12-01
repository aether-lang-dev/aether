## What and why

<!-- What changes for a user of Aether, and why. One paragraph. -->

Closes #

<!-- One keyword per issue: "Closes #1, Closes #2". Use "Part of #N" when the PR does only part of an issue. -->

## The test that fails without this

<!-- The test file(s), and what they printed on main before the change. -->

## Checked

- [ ] `./build/ae fmt std examples tests`
- [ ] `make check-docs check-tests`
- [ ] `make test` and `make test-ae` on: <!-- your platform -->
- [ ] A changelog fragment (`make add-changelog`)
- [ ] Docs updated where behaviour changed (language reference, module README)
- [ ] Strings, closures and the values built from them follow the ownership rules R1 to R4 ([ownership-model.md](https://github.com/aether-lang-dev/aether/blob/main/docs/design/ownership-model.md)), or the change does not touch them
- [ ] For a speed change: `make bench-core` numbers against `main`

## Notes for the reviewer

<!-- Anything a reviewer should look at first, any decision you were unsure of, and what is left for later (with its issue). -->
