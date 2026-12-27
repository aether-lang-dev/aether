# Where Aether runs

One compiler, every target. Each release ships a prebuilt toolchain for
Linux, macOS (x86_64 and arm64), Windows, FreeBSD and Android, and from any
of them `ae build --target=<triple>` cross-compiles a program, with zig as
the C toolchain: no cross-gcc and no target sysroot to install, except for
FreeBSD and Android, whose sysroots the release ships
([build-system.md](build-system.md#ae-build---targettriple-cross-os-via-a-zig-cc-backend)).

"It compiles" has hidden real bugs before, so each target says how far it is
checked:

| Level | Meaning |
|---|---|
| **Tested** | The test suite runs on the target, on every pull request. |
| **Run** | Programs are built and run on the target (natively, in a VM or under emulation) on every pull request, but not the whole suite. |
| **Built** | Compiled and linked on every pull request or release; nothing runs on the target in CI. |
| **Documented** | Supported by the driver and described in the docs; no CI job checks it. |

Every cell below names the job that earns it. A target moves up a level only
with a job that proves it.

## Released toolchains (the hosts `ae` runs on)

From `.github/workflows/release.yml`. Each is built, then tested with
`make test`, `make test-ae`, `make test-install` and
`make test-release-archive` (Windows: its own test step), and checked against
the previous release's ABI.

| Host | Built on | Level | Evidence |
|---|---|---|---|
| Linux x86_64 (glibc 2.35 and later) | ubuntu-22.04 | Tested | `release.yml` `build`, `ci.yml` `Linux / GCC`, `Linux / Clang`, `Linux / Hardened (gcc)`, plus ASan, TSan and UBSan (`asan.yml`, `tsan.yml`, `ubsan.yml`) |
| macOS arm64 | macos-latest | Tested | `release.yml` `build`, `ci.yml` `macOS / Clang (ARM64)`, `ci-macos-leaks` |
| macOS x86_64 | macos-15-intel | Tested | `release.yml` `build`, `ci.yml` `macOS / Clang (x86_64)` |
| Windows x86_64 (UCRT64) | windows-latest | Tested | `release.yml` `build`, `windows.yml` `build-mingw`, `ci.yml` `ci-windows`; ownership grid (`windows.yml` `ownership-grid`) |
| FreeBSD x86_64 | cross-built on Linux | Tested | `ci.yml` `ci-freebsd-cross`; `ci-freebsd-native` (native build and unit tests in a FreeBSD VM) |
| Android aarch64 | cross-built on Linux | Built | `release.yml` `build-android` |

The glibc floor and the musl alternative: [release-glibc-portability.md](release-glibc-portability.md).

## Cross-compile targets (`ae build --target=<triple>`)

| Triple | Level | Evidence |
|---|---|---|
| `x86_64-linux-musl` | Run | `ci.yml` `ci-sqlite-cross`: builds contrib.sqlite's spec and runs it natively |
| `aarch64-linux-musl` | Run | `ci.yml` `ci-sqlite-cross`: runs the spec under qemu-user |
| `x86_64-windows` | Run | `windows.yml` `windows-cross` builds; `windows-wine` runs the tests under Wine on Linux |
| `x86_64-freebsd` | Built | `ci.yml` `ci-freebsd-cross`; the base sysroot is yours to fetch (aether-crossbuild), no release since 0.1036.0 ships one |
| `aarch64-linux-android` | Built | `ci.yml` `ci-android-cross` |
| `x86_64-linux`, `aarch64-linux` (glibc) | Documented | [build-system.md](build-system.md#ae-build---targettriple-cross-os-via-a-zig-cc-backend) |
| `x86_64-macos`, `aarch64-macos` | Documented | as above |
| `riscv64-linux-musl`, `loongarch64-linux-musl` | Documented | as above (static; run under `qemu-riscv64` / `qemu-loongarch64`) |
| `aarch64-ios`, `aarch64-ios-simulator`, `x86_64-ios-simulator`, `aarch64-ios-macabi`, `x86_64-ios-macabi` | Documented | [cross-ios.md](cross-ios.md) |

## Other backends and platforms

| Target | Level | Evidence |
|---|---|---|
| RISC-V 64 Linux (cross-gcc build of the toolchain itself) | Run | `ci.yml` `ci-riscv64`: `make ci-riscv64` under qemu |
| WebAssembly (Emscripten), `wasm32-wasi` | Built | `ci.yml` `ci-wasm`: `make ci-wasm` |
| Embedded ARM Cortex-M4 (freestanding runtime) | Built | `ci.yml` `ci-embedded`: `make ci-embedded` (syntax check of the runtime with arm-none-eabi-gcc) |
| ESP32 (Xtensa, ESP-IDF) | Run | `ci.yml` `ci-esp32`: `make ci-esp32` under QEMU |
| Cooperative scheduler (no threads) | Tested | `ci.yml` `ci-coop`: `make ci-coop` |
| No OpenSSL | Tested | `ci.yml` `ci-no-openssl` |

## Checked outside CI

Some platforms are checked on maintainers' machines rather than GitHub's,
and are not counted in the levels above:

- **FreeBSD, natively, with Capsicum and Casper enforced**:
  [tests/freebsd/](../tests/freebsd/README.md) (`nightly.sh`, `run.sh`).
- **A rolling-release Linux with a newer GCC and Clang** (CachyOS): every
  contrib module type-checked, its tests built and run:
  [tests/cachyos/](../tests/cachyos/README.md).
- NetBSD and OpenBSD: built and run by hand before some releases; no
  harness in this repository yet.

## Gaps

What would move a target up a level:

- `aarch64-linux` (glibc) and the macOS triples, cross-built from Linux: no
  CI job builds them. A smoke check (below) would make them **Built**, and
  `aarch64-linux` **Run** under qemu-user with the arm64 libc.
- `riscv64-linux-musl`, `loongarch64-linux-musl`: the same smoke check, run
  under `qemu-riscv64` / `qemu-loongarch64` (8.1 or newer), would make them
  **Run**.
- iOS: an `aarch64-ios-simulator` build on the macOS runner would make it
  **Built**.
- Android: running the probe on an emulator would make it **Run**.
- Linux arm64 has no prebuilt release toolchain.

### A smoke check per triple

One job, not one per triple: build a small probe with
`ae build --target=<triple>` for every triple, and run it wherever qemu-user
can (the musl triples are static, so they need no sysroot). Hello world only
proves the toolchain path, compiler, runtime, standard library and link; the
probe should also touch what breaks per platform: a file, a subprocess, a
regex, an actor message. FreeBSD's runtime bugs in `serve_file`, `sh -c` and
regex went unnoticed for months behind a clean cross-build.

### A weekly run, so no target drifts

Proposed, not yet written. The smoke check need not cost every pull request
its minutes: what breaks a cross target (a zig pin, a platform `#ifdef`, a
link line) changes rarely. So:

- **Weekly**, on a schedule, and by hand (`workflow_dispatch`).
- **On a pull request only when it touches cross code**: `tools/ae_cross.c`,
  `tools/ae_zig_pin.h`, and the runtime's per-platform sources.
- **Before every release**, called from `release.yml`, so a tag never ships
  a target that stopped building.

The cost of weekly is that a break can surface a week late, behind several
merges, and has to be bisected; the path filter and the release gate keep
that rare. Estimated cost: about eight minutes a week.

### Targets to add

Seven targets with real users that can be run, not just built: under
qemu-user, or on a lab VM.

| Target | Why |
|---|---|
| `armv7-linux-musleabihf` (and `-gnueabihf`) | Raspberry Pi and cheap ARM boards; and the first test of the runtime on 32-bit Linux |
| `aarch64-windows` | Windows on ARM laptops |
| `powerpc64le-linux-musl` | IBM POWER servers |
| `s390x-linux-musl` | Mainframes; big-endian, so a real test for byte-order bugs |
| `aarch64-freebsd` | ARM servers running FreeBSD; needs a base sysroot, as `x86_64-freebsd` does |
| `x86_64-netbsd` | Already checked by hand; needs a sysroot |
| `riscv64-linux` (glibc) | Beside the musl triple, for RISC-V distributions |

Each needs a triple in `tools/ae_cross.c` (and a sysroot for the BSDs) as
well as a cell in the smoke check. That would take the cross targets from
about 15 to about 22, each at **Run** rather than **Built**.

Before promising `armv7`, find out whether the runtime assumes 64 bits
(pointer-sized atomics, `long` as 64 bits in the scheduler). ESP32 works, but
through ESP-IDF's own build; a first smoke run would answer it.

**Not proposed:** mips, mipsel, mips64 and mips64el, sparc64, riscv32, x32,
`aarch64_be`, armv6 and thumbv7, i686, and MSVC. Few users, and each is a
standing cost; 32-bit and big-endian bugs are better found once through
`armv7` and `s390x`. i686 and MSVC would need ABI decisions in Aether itself,
not just a triple.
