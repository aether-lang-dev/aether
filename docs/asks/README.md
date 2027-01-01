# Asks

An ask is a request from a project built on Aether (aeb, aeo, aether-ui,
servirtium-vcr, selaenium, sae, nib-code, aether-guest-languages, the esp32
and other ports), written where it bit: what it was doing, what Aether did
instead, a reproducer, and the shape of fix it wants. The answer is a reply
beside it, `REPLY-<name>.md`, saying what changed and which release carries
it. Most asks are written in the asking project's own `asks/` directory, so
only the reply is here; the ones written for this repository have both files.

The convention, and why it is a register rather than issues alone, is in
#1649. Each file describes Aether as of the release it names: a reproducer in
one is a bug since fixed, and an API in one is as it was proposed. The
regression test that settled each ask is what checks the behaviour now, and
the CHANGELOG has the change itself. (`make check-docs` does not compile the
code blocks here, for that reason.)

A new ask from a downstream project goes in its own repository's `asks/`, or
here when it has none, as `<short-name>.md`; its answer is
`REPLY-<short-name>.md`. A follow-up to an answered ask is a new ask, not a
reply. `PROPOSAL-` is a plan written for the other maintainer rather than an
answer to anyone.

## Asks written here

| Ask | From | Status |
|---|---|---|
| [closure-capture-two-level-red-reproducers](closure-capture-two-level-red-reproducers.md) | OpenDisk-ae port | Fixed in 0.718.0 (#2189) |
| [closure-locals-unified-with-outer-block-names-emit-undeclared-c](closure-locals-unified-with-outer-block-names-emit-undeclared-c.md) | aeb | Fixed in part in 0.697.0 (#2114); the rest below |
| [closure-promotion-still-live-on-0697-after-partial-fix](closure-promotion-still-live-on-0697-after-partial-fix.md) | servirtium-vcr | Fixed; `tests/regression/test_closure_local_shadows_uncaptured_outer_block_name.ae` |
| [discarded-call-struct-temp-void](discarded-call-struct-temp-void.md) | aeo | Fixed in 0.805.0 |
| [esp-idf-cooperative-task-local-execution-state](esp-idf-cooperative-task-local-execution-state.md) ([reply](REPLY-esp-idf-cooperative-task-local-execution-state.md)) | esp32 | Shipped in 0.936.0 (#3804); design in `docs/design/task-execution-contexts.md` |
| [gcc16-ipa-bit-cp-miscompiles-emitted-c](gcc16-ipa-bit-cp-miscompiles-emitted-c.md) | selaenium | Fixed in 0.701.0 (#2128) |
| [selective-import-extern-short-name-in-module](selective-import-extern-short-name-in-module.md) | aeo | Fixed in 0.804.0 (#2714) |
| [strbuilder-finish-headerless-string-is-on2-to-scan](strbuilder-finish-headerless-string-is-on2-to-scan.md) ([reply](REPLY-strbuilder-finish-headerless-string-is-on2-to-scan.md)) | LangArena port | Fixed in 0.675.0 |
| [tls13-external-psk-client](tls13-external-psk-client.md) ([reply](REPLY-tls13-external-psk-client.md)) | esp32 | Shipped in 0.936.0 (#3804) |
| [tls-client-absolute-deadlines-and-cancellation](tls-client-absolute-deadlines-and-cancellation.md) ([reply](REPLY-tls-client-absolute-deadlines-and-cancellation.md)) | esp32 | Shipped in 0.936.0 (#3804); design in `docs/design/tcp-tls-deadlines-and-cancellation.md` |

## Replies to asks written elsewhere

| Reply | Asked by | Status |
|---|---|---|
| [ae-lib-dir-binary-library-by-file-name](REPLY-ae-lib-dir-binary-library-by-file-name.md) | aether-guest-languages | Fixed in 0.935.0 |
| [aether-closure-capture-early-return](REPLY-aether-closure-capture-early-return.md) | sae | Already fixed by 0.908.0 |
| [aether-closure-drain-through-fn-store](REPLY-aether-closure-drain-through-fn-store.md) | aether-ui | Fixed in 0.801.0 (#2703) |
| [aether-fs-stat-flock-exclusive](REPLY-aether-fs-stat-flock-exclusive.md) | nib-code | Shipped in 0.915.0 (#3696) |
| [aether-hide-one-member](REPLY-aether-hide-one-member.md) | sae | Shipped in 0.911.0 (#3653) |
| [aether-http-client-interim-1xx](REPLY-aether-http-client-interim-1xx.md) | servirtium-vcr | Fixed in 0.910.0 (#3655) |
| [aether-ipc-write-sigpipe](REPLY-aether-ipc-write-sigpipe.md) | nib-code | Fixed in 0.914.0 (#3694) |
| [aether-module-basename-collision](REPLY-aether-module-basename-collision.md) | nib-code | Fixed in 0.914.0 (#3694) |
| [aether-program-global-leaks-into-module-scope](REPLY-aether-program-global-leaks-into-module-scope.md) | aether-ui | Fixed in 0.803.0 (#2712) |
| [aether-ptr-passed-as-string](REPLY-aether-ptr-passed-as-string.md) | nib-code | Fixed in 0.914.0 (#3694) |
| [aether-push-call-result-string](REPLY-aether-push-call-result-string.md) | nib-code | Fixed in 0.914.0 (#3694) |
| [aether-qualified-slice-local](REPLY-aether-qualified-slice-local.md) | nib-code | Fixed in 0.914.0 (#3694) |
| [aether-quickjs-async-eval-and-interrupt](REPLY-aether-quickjs-async-eval-and-interrupt.md) | nib-code | Shipped in 0.916.0 (#3698) |
| [aether-run-stdio-stderr](REPLY-aether-run-stdio-stderr.md) | nib-code | Shipped in 0.914.0 (#3694) |
| [aether-signal-flag-and-tty-echo](REPLY-aether-signal-flag-and-tty-echo.md) | nib-code | Shipped in 0.915.0 (#3696) |
| [aether-spawn-tree-dies-with-parent](REPLY-aether-spawn-tree-dies-with-parent.md) | selaenium | Shipped in 0.934.0 |
| [aether-staticlib-omits-source-files](REPLY-aether-staticlib-omits-source-files.md) | servirtium-vcr | Fixed in 0.934.0 |
| [builder-local-resolves-to-module-function](REPLY-builder-local-resolves-to-module-function.md) | aeb | Fixed in 0.803.0 (#2712) |
| [contrib-quickjs-length-aware-strings](REPLY-contrib-quickjs-length-aware-strings.md) | aether-guest-languages | Fixed in 0.935.0 |
| [contrib-quickjs-op-budget-and-exception-handle](REPLY-contrib-quickjs-op-budget-and-exception-handle.md) | aether-guest-languages | Shipped in 0.935.0 |
| [factor-refused-opendir-hangs](REPLY-factor-refused-opendir-hangs.md) | aether-guest-languages | Not Aether's: Factor hangs the same way without the preload |
| [freebsd-release-casper-link](REPLY-freebsd-release-casper-link.md) | aeo | Fixed in 0.932.0 (#3795) |
| [index-sugar-for-intarr-floatarr-longarr](REPLY-index-sugar-for-intarr-floatarr-longarr.md) | — | Answered by typed views (see its update of 2026-09-23) |
| [loop-store-moves-local](REPLY-loop-store-moves-local.md) | nib-code | Fixed in 0.910.0 (#3655) |
| [optional-return-frees-string](REPLY-optional-return-frees-string.md) | nib-code | Fixed in 0.910.0 (#3655) |
| [quickjs-array-find-interrupt](REPLY-quickjs-array-find-interrupt.md) | sae | Fixed in 0.934.0 (quickjs-ng 0.18.0) |
| [quickjs-typed-array-bytes](REPLY-quickjs-typed-array-bytes.md) | sae | Shipped in 0.801.0 (#2703) |
| [shared-map-nul](REPLY-shared-map-nul.md) | aether-guest-languages | Fixed in 0.935.0 |
| [sqlite-authorizer](REPLY-sqlite-authorizer.md) | sae | Shipped in 0.801.0 (#2703) |

## Proposals

| Proposal | Status |
|---|---|
| [PROPOSAL-one-capability-vocabulary](PROPOSAL-one-capability-vocabulary.md) | A plan for one capability vocabulary across Aether, aeb and aeo; written 2026-10-23 (#3124), not yet decided |
| [PROPOSAL-qualified-names-in-libraries](PROPOSAL-qualified-names-in-libraries.md) | Full-path names for every member a library exports, structs included, so a package such as Ae3D builds as one library; written 2026-12-11, carried out in 0.981.0 (#4038) |
| [PROPOSAL-libraries-built-from-libraries](PROPOSAL-libraries-built-from-libraries.md) | Libraries that depend on libraries: merged within a repository, linked across them, private unless exposed, checked by interface hash; written 2026-12-12, not yet decided |
| [PROPOSAL-verify-untrusted-images](PROPOSAL-verify-untrusted-images.md) | A checked reader for untrusted byte images, as `std.verify`, with six questions for Nic (2026-12-18); answered: carried out as a strict mode of `std.bytes.cursor` with `std.zip` reading through it, `std.verify` removed |
| [PROPOSAL-return-err-from](PROPOSAL-return-err-from.md) | `return E from f`: an error returned from an outer call several frames up, through direct calls only, lowered to a slot in that call's frame; written 2026-12-30 with its questions answered in Nic's absence; stages 1 and 2 built (the language reference's "`return E from f`", and `std.msgpack`'s decoder) |
