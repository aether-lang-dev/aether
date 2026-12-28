# Getting Started with Aether

This page installs Aether, runs a first program, and starts a project. The
language itself is taught by [the path through the examples](../examples/README.md),
with [the tutorial](tutorial.md) beside it; [Learn Aether](#learn-aether) at
the end says how they fit together.

## Installation

### Linux, macOS and FreeBSD

```bash
curl -sSL https://raw.githubusercontent.com/aether-lang-dev/aether/main/get.sh | sh
```

[get.sh](../get.sh) installs the latest release into `~/.local` without
sudo. It checks the archive against the release's SHA256SUMS before
unpacking it, and against its cosign signature too when cosign is installed
([release signing](release-signing.md)), and tells you when `~/.local/bin`
is not on your `PATH` or another `ae` comes first on it. Where no prebuilt
binary exists for the platform it builds from source, which needs a C
compiler and GNU make.

To read the script before it runs, or to change what it installs, download
it first:

```bash
curl -fsSLO https://raw.githubusercontent.com/aether-lang-dev/aether/main/get.sh
sh get.sh                             # the latest release
sh get.sh v0.974.0                    # a given one, by its tag on the releases page
AETHER_FROM_SOURCE=1 sh get.sh        # build from source even where a prebuilt exists
sudo PREFIX=/usr/local sh get.sh      # system-wide; it writes nothing outside PREFIX
```

### Windows

In PowerShell (the Windows PowerShell 5.1 every Windows has, or PowerShell 7):

```powershell
$ProgressPreference = 'SilentlyContinue'
$rel = Invoke-RestMethod https://api.github.com/repos/aether-lang-dev/aether/releases/latest
$zip = ($rel.assets | Where-Object name -like '*-windows-x86_64.zip').name
$url = "https://github.com/aether-lang-dev/aether/releases/download/$($rel.tag_name)"
Invoke-WebRequest -UseBasicParsing "$url/$zip" -OutFile $zip
Invoke-WebRequest -UseBasicParsing "$url/SHA256SUMS" -OutFile SHA256SUMS
$want = ((Get-Content SHA256SUMS) -match " \*?$([regex]::Escape($zip))$" -split '\s+')[0]
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $want) { throw "checksum mismatch for $zip" }
Expand-Archive $zip -DestinationPath "$env:LOCALAPPDATA\Programs\aether"
[Environment]::SetEnvironmentVariable('Path', "$env:LOCALAPPDATA\Programs\aether\bin;" + [Environment]::GetEnvironmentVariable('Path', 'User'), 'User')
```

That downloads the latest release and its SHA256SUMS, refuses an archive
whose hash does not match, unpacks it and puts its `bin` on your user
`PATH`. Open a new terminal, then:

```powershell
ae version
ae init hello
cd hello
ae run
```

The first build needs a C compiler. `ae` uses the one `$AE_CC` or `$CC`
names, else a `gcc` on `PATH`, else one it downloaded before to
`%USERPROFILE%\.aether\tools`; failing all three it downloads the pinned
[WinLibs](https://winlibs.com/) GCC 14.2 (about 250 MB, once) and checks it
against a SHA-256 built into `ae` before unpacking it. No MSYS2 is needed to
run Aether; building Aether itself from source on Windows is
[below](#building-from-source-on-windows).

The release's prebuilt runtime is built for MSYS2's MINGW64 GCC (the msvcrt
C runtime), and the GCC `ae` downloads targets UCRT. With that GCC, or any
other UCRT one, `ae` compiles the runtime from source instead: up to a
minute on the first build, cached afterwards. That runtime has no OpenSSL or
zlib ([#4013](https://github.com/aether-lang-dev/aether/issues/4013)). TLS
then runs on Aether's own TLS 1.3 client and server, which a program links
by importing `std.cryptography.tls13_client` or
`std.cryptography.tls13_server` (without the import, the request or
`http.server_set_tls` returns an error naming it), and std.zlib returns
"zlib unavailable". For OpenSSL and zlib, install [MSYS2](https://www.msys2.org/), run
`pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-openssl mingw-w64-x86_64-zlib mingw-w64-x86_64-ca-certificates`
in its "MSYS2 MINGW64" shell, and put `C:\msys64\mingw64\bin` on `PATH`
ahead of other compilers. `ae build -v` says which runtime it links.

### A release archive by hand

Every [release](https://github.com/aether-lang-dev/aether/releases/latest)
has an archive per platform, `aether-<version>-<platform>.tar.gz` with
`<platform>` one of `linux-x86_64`, `macos-arm64`, `macos-x86_64`
and `android-aarch64` (a `.zip` for `windows-x86_64`), and a `SHA256SUMS`
beside them. FreeBSD has no archive since 0.1036.0: `get.sh` builds from
source there. Check the archive before unpacking it:

```bash
VER=$(curl -fsSI https://github.com/aether-lang-dev/aether/releases/latest | sed -n 's#^[Ll]ocation: .*/tag/v\([^[:space:]]*\).*#\1#p')
PLATFORM=linux-x86_64        # or macos-arm64, macos-x86_64, android-aarch64
curl -fsSLO "https://github.com/aether-lang-dev/aether/releases/download/v$VER/aether-$VER-$PLATFORM.tar.gz"
curl -fsSLO "https://github.com/aether-lang-dev/aether/releases/download/v$VER/SHA256SUMS"
grep " aether-$VER-$PLATFORM.tar.gz\$" SHA256SUMS | sha256sum -c - \
  && mkdir -p ~/.local/aether && tar xzf "aether-$VER-$PLATFORM.tar.gz" -C ~/.local/aether
export PATH="$HOME/.local/aether/bin:$PATH"   # and in ~/.bashrc or ~/.zshrc to keep it
```

The first line reads the latest version; set `VER` yourself to pin one. On
macOS use `shasum -a 256 -c -` in place of `sha256sum -c -`. The
archive is unpacked only when its hash matches.

### From a clone, with `install.sh`

```bash
git clone https://github.com/aether-lang-dev/aether.git
cd aether
./install.sh
```

This builds the compiler, the `ae` tool and the standard library and
installs them to `~/.aether`, together with the VS Code extension and
[version management](#version-management). Open a new terminal (or `source`
your `~/.bashrc`, `~/.zshrc` or `~/.bash_profile`) and `ae` is on your
`PATH`. `./install.sh /usr/local` installs system-wide (needs sudo), and
`./install.sh --contrib-too` also builds the native contrib modules (sqlite,
avcodec, ...) whose development libraries the machine has.

It needs a C compiler and GNU make, and says what to install when one is
missing:

| Platform | Command |
|---|---|
| macOS | `xcode-select --install` |
| Debian, Ubuntu, Mint | `sudo apt-get install build-essential` |
| Fedora | `sudo dnf install gcc make` |
| RHEL, Rocky, AlmaLinux | `sudo yum install gcc make` |
| Arch, Manjaro | `sudo pacman -S base-devel` |
| openSUSE | `sudo zypper install gcc make` |
| Alpine | `apk add build-base` |

On NetBSD and OpenBSD, [Building on NetBSD / OpenBSD](bootstrap-from-source.md#building-on-netbsd--openbsd)
has the packages and `gmake CC=cc`.

### Building without installing

```bash
make ae
./build/ae version
```

This builds `ae` and the compiler in `build/`; use `./build/ae` in place of
`ae`. [CONTRIBUTING](../CONTRIBUTING.md#your-first-contribution) goes on
from here.

### Building from source on Windows

The Aether build is GNU-make based, and the supported way to run it on Windows is MSYS2, below; `nmake` from a Visual Studio Developer Prompt **will not work** (the Makefile uses GNU-only syntax that NMAKE can't parse).

**Just running Aether? Skip this section** and use the [release binary](https://github.com/aether-lang-dev/aether/releases), no MSYS2 setup required.

**Building from source, recommended (MSYS2 / MinGW-w64):**

1. Install [MSYS2](https://www.msys2.org/) and open the **MSYS2 MinGW 64-bit** shell (not the bare MSYS shell).
2. Install the toolchain:
   ```bash
   pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-make \
             mingw-w64-x86_64-openssl mingw-w64-x86_64-zlib \
             mingw-w64-x86_64-ca-certificates pkg-config make bc
   ```
3. Clone and build:
   ```bash
   git clone https://github.com/aether-lang-dev/aether.git
   cd aether
   make ci   # full suite: compiler, ae, stdlib, REPL, C tests, .ae tests, examples
   ```

For HTTPS to verify certificates on Windows, both TLS stacks (OpenSSL and the pure-Aether client) trust every certificate in the system ROOT store, the one Windows itself uses, together with the first of these bundle files that exists:

| Where | Bundle |
|---|---|
| The release archive, beside the program | `<root>\share\ssl\ca-bundle.crt` for `<root>\bin\prog.exe` (`share\ssl\` in the program's own directory when it is not in a `bin\`) |
| MSYS2 + `mingw-w64-x86_64-ca-certificates` | `C:\msys64\mingw64\etc\ssl\certs\ca-bundle.crt`, the UCRT64 one, then `etc\ssl\cert.pem` in each |
| Git for Windows | `C:\Program Files\Git\mingw64\etc\ssl\certs\ca-bundle.crt` |

So a program copied to a machine with neither MSYS2 nor Git for Windows still makes HTTPS requests. The bundle joins the store rather than replacing it because Windows adds a root certificate to its store only the first time it needs one, so the store of a machine that has never met a server can lack the root that server chains to.

`SSL_CERT_FILE` (a PEM bundle) or `SSL_CERT_DIR` (a directory of PEM files, `;`-separated) replaces all of that when set, for a corporate CA, a custom bundle or a test CA. It takes the bundle's **native Windows** path:

```bash
export SSL_CERT_FILE="C:/Program Files/Git/mingw64/etc/ssl/certs/ca-bundle.crt"
```

An MSYS-style path (`/mingw64/...`) will not work: a compiled Aether program is a plain Win32 binary and does not inherit MSYS2's virtual mounts. An `SSL_CERT_FILE` that cannot be read fails every HTTPS request at the handshake, on both stacks, rather than falling back to the store.

Note also that a source build without OpenSSL has no TLS backend linked at all; such a program must `import std.cryptography.tls13_client` to get HTTPS. The error message says so if you forget.

**Native MSVC (cl.exe / nmake):** not a supported build path. The MSVC job in CI checks that the public headers parse under `cl.exe`, and that the C the compiler writes for a set of programs compiles under it (`make test-msvc-compat` runs the same check locally; that C has no GNU statement expressions, #2765), but the build itself requires GNU make. The MSYS2 MinGW build above is the supported source build on Windows.

### Editor Setup

For syntax highlighting and a better development experience:

**VS Code / Cursor:**
```bash
cd editor/vscode
./install.sh
```

Features included:
- Syntax highlighting with TextMate grammar
- Custom "Aether Erlang" dark theme optimized for Aether code
- `.ae` file icons
- Basic language configuration (comments, brackets, etc.)

After installation, open any `.ae` file and VS Code will automatically apply syntax highlighting. Select the "Aether Erlang" theme via `Preferences > Color Theme` for the best experience.

## Your First Aether Program

Create `hello.ae`:

```aether
main() {
    name = "Aether"
    println("Hello, ${name}!")
}
```

Run it:

```bash
ae run hello.ae
```

`ae run` compiles the file to C, builds it and runs it, keeping the build
in a cache so the next run of an unchanged file starts at once. The other
everyday commands:

```bash
ae build hello.ae -o hello      # an executable
./hello
ae check hello.ae               # report every error, build nothing
ae fmt hello.ae                 # format in place (--check to only check)
ae build --target wasm hello.ae # WebAssembly; needs Emscripten (emcc) on PATH
node hello.js
```

## A Project

```bash
ae init myproject
cd myproject
ae run
ae test
```

`ae init` writes `aether.toml`, `src/main.ae`, a first test
(`tests/main_test.ae`, one passing `std.spec` case), a `README.md` and a
`.gitignore`; the name is letters, digits, `-` and `_`, starting with a
letter. `ae run` and `ae build` in the directory build the program
`aether.toml` names, and `ae test` runs the tests under `tests/`, files
named `test_*.ae` or `*_test.ae` ([Testing](testing.md)). The
configuration `ae init` writes:

```toml
[package]
name = "myproject"
version = "0.1.0"
description = "A new Aether project"
# license = "MIT"  # The license you publish under, as an SPDX identifier
# modules = "mylib, mylib/internal"  # Importable modules, if this is a library
# modules = "."  # Export the package ROOT (for a core/*.ae package whose modules import each other as import core.*)

[[bin]]
name = "myproject"
path = "src/main.ae"

[dependencies]

[build]
target = "native"
# link_flags = "-lsqlite3 -lcurl"  # Add extra linker flags
```

`modules` is for a package other projects import. `link_flags` links C
libraries a program calls through `extern`
([C interoperability](c-interop.md)). A project's own modules live in
`lib/<name>/module.ae`; [the modules example](../examples/01-language/14-modules/main.ae)
shows one, and [`--lib`](../examples/06-tooling/04-lib-path/main.ae) adds
more directories to search.

### Packages

```bash
ae add github.com/user/repo          # the default branch
ae add github.com/user/repo@v1.0.0   # a version
ae add github.com/user/repo@v1.1.0 --update   # move a pinned dependency
```

GitHub, GitLab, Bitbucket, Codeberg and self-hosted forges work the same
way. `ae add` needs no git: it takes the archive the forge serves, pins the
hash of its tree in `aether.toml`, and refuses a later fetch that is not
that tree. With a version, it takes the package's release artifact for your
platform when the package publishes one. [Package fetching](package-fetching.md)
has the rest: mirrors, release artifacts, and publishing binary packages.

## The `ae` command

`ae` is the single entry point for everything, like `go` or `cargo`:

```bash
ae init <name>           # Create a new project
ae run [file.ae]         # Compile and run (file or project)
ae build [file.ae]       # Compile to executable
ae build --trace f.ae    # ...with message tracing compiled in (docs/message-tracing.md)
ae check [file.ae]       # Report every error a build would, without the C compiler or a program
ae fmt [--check] [path]  # Format source (stdin, or .ae files/dirs in place)
ae fmt --short-names src # Rewrite json.json_free(v) as json.free(v) where both are one function
ae test [file|dir]...    # Discover and run tests (every file and directory named)
ae examples [dir]        # Build the example programs (examples/README.md)
ae add <host/user/repo>  # Add a dependency (any forge; no git, hash-pinned)
ae repl                  # Start interactive REPL
ae cache                 # Show build cache info
ae cache gc              # Trim the cache to its limit (AETHER_CACHE_MAX_MB, default 5120)
ae cache clear           # Clear the build cache
ae inspect [file.ae]     # Show what a script declares (imports, capabilities, exports)
ae bindgen consts <h>    # Import C macro constants from a header as Aether consts
ae cflags                # Print -I/-L/-laether for embedding in external builds
ae checksec <binary>     # Report the hardening a built artifact carries
ae lib-path              # Print the resolved module-search chain
ae lib-info <library>    # Print the symbol catalog of an --emit=lib library
ae version               # Show current version
ae upgrade               # Install the latest release and switch to it
ae install <v>           # Install a specific release (latest if omitted)
ae use <v>               # Switch to an installed version
ae version list          # List all available releases
ae version installed     # List only the releases installed locally
ae version gc --keep 3   # Prune the store to the newest 3
ae version dedupe        # Share identical files across versions
ae help                  # Show all commands
ae <command> --help      # A command's own options (or -h); runs nothing
```

In a project directory (with `aether.toml`), `ae run` and `ae build` compile `src/main.ae` as the program entry point. You can also pass `.` as the directory: `ae run .` or `ae build .`.

**Using Make (alternative):**

```bash
make compiler                    # Build compiler only
make ae                          # Build ae CLI tool
make test                        # Run runtime C test suite
make test-ae                     # Run .ae source tests
make test-all                    # Run all tests
make examples                    # Build and run every example, checking its output
make -j8                         # Parallel build
make help                        # Show all targets
```

## Tools for When You Are Stuck

**`ae help <script.ae>`** turns the compiler's terse findings into
suggestions: a misspelt name, a missing import, a YAML-shaped line inside a
builder block. `--fix` applies the safe rewrites after showing the diff,
and `--json` is for CI. It makes no network call and runs nothing
([Config-IS-Code Diagnostics](cic-help.md),
[an example](../examples/06-tooling/05-ae-help/broken.ae)).

**`ae repl`** evaluates as you type. Assignments and constants persist,
multi-line blocks continue until their braces close, `:show` prints the
session, `:reset` clears it and `:quit` leaves.

```
ae> x = 5
ae> println(x * 2)
10
ae> :quit
```

## Learn Aether

Four documents, each with one job:

1. **[The path](../examples/README.md)**: the examples in order, from the
   first program to actors, the standard library, C, the sandbox, the
   tools and whole programs. Each is one file that teaches one idea and
   says how to run it. CI builds every one, and runs those that run
   unattended to check they still print the output written at their end.
2. **[The tutorial](tutorial.md)**: the path told as a story. A chapter per
   part, saying what each step shows and why it comes there, with programs
   CI runs, the mistakes newcomers make and exercises with answers; a
   quick reference of the syntax closes it.
3. **[Build a service](build-a-service.md)**: one program from an empty
   directory to a tested, sandboxed release build, step by step.
4. **[The language reference](language-reference.md)**: everything, to look
   up. The [glossary](glossary.md) defines the words the others use.

Coming from another language? [Coming from Go, Rust or
Erlang](coming-from-go-rust-erlang.md) says what carries over. [The
documentation map](README.md) lists every other guide by what it is for.

Start with the first chapter of the tutorial and its examples, run each
one, and change it.

## Version Management

Install, upgrade, and switch between Aether releases without reinstalling:

```bash
ae upgrade              # Install the latest release and switch to it
ae install v0.830.0     # Install a specific release (latest if omitted)
ae use v0.830.0         # Switch to an installed version
ae version              # Show current version
ae version list         # List all available releases (marks installed/active)
ae version installed    # List only what is installed locally
```

`ae install` / `ae use` are the short forms of `ae version install` /
`ae version use`, which still work. `ae upgrade` (alias `ae update`) is a
no-op when you are already on the latest release.

Versions are stored in `~/.aether/versions/`. The active version is symlinked to `~/.aether/current` (Linux/macOS) or copied to `~/.aether/bin/` (Windows).

Before a release archive is unpacked, `ae install`, `ae upgrade` and `get.sh`
check it against the release's `SHA256SUMS` and the sha256 digest GitHub's API
lists for it; with `cosign` installed they verify the keyless signature of
`SHA256SUMS`, and with `gh` installed and logged in the archive's build
provenance (`gh attestation verify`). They refuse an archive that fails a check,
and say which checks they could not make. A release from before these files
existed is checked against GitHub's digest alone, which needs the API (its rate
limit is 60 requests an hour; set `GITHUB_TOKEN` to raise that). See
[release-signing.md](release-signing.md).

`ae version` tells you when a newer release exists, naming it and pointing at
`ae upgrade`. It matters more than it sounds: `ae run` resolves the standard
library from the install rather than from a checkout, so on a toolchain that has
aged the stdlib answers too, and a function added since resolves as undefined.
The same line appears when a build fails, which is where that symptom shows up.
The check asks GitHub at most once a day and caches the answer in
`~/.aether/cache`, so `ae version` still answers offline, and it says nothing at
all when the check cannot be made. Nothing updates itself; the decision is
yours.

`ae version list` asks GitHub what exists and marks the releases it also finds
locally, so it answers "what could I install?". `ae version installed` reads
only the disk, which is the question to ask when your installs have aged out of
the release window (they will show no Status in `list`) or when you are offline.

### Reclaiming disk space

Each release occupies its full size, so a store of several releases gets large.
Two commands prune it:

```bash
ae version remove v0.829.0       # Remove one or more installed releases
ae version gc --dry-run          # Show what gc would remove
ae version gc --keep 3           # Keep the newest 3, remove the rest
ae version gc --keep 3 --dedupe  # ...and share identical files afterwards
ae version dedupe                # Share identical files, remove nothing
```

Both `remove` and `gc` refuse to delete the release you are using, whether
that is the one `current` points at or the one `~/.aether/active_version`
pins, so the worst case is that they decline. Versions are ordered numerically,
not alphabetically, so `--keep 2` on a store containing v0.9.0 and v0.10.0 keeps
v0.10.0.

`dedupe` reclaims space without removing anything, by pointing identical files
at the same storage. Roughly 70% of a multi-version store is byte-identical, and
about 20% of a *single* version is duplicated between `include/aether/` and
`share/aether/`, so it is worth running even with one release installed. It
prefers copy-on-write reflinks (btrfs, XFS with `reflink=1`, APFS) and falls
back to hardlinks; where the filesystem supports neither (FAT, some network
mounts, a Windows account without Developer Mode), it reports that and changes
nothing. It never alters file contents, and it is safe to re-run: a second pass
finds nothing left to share.

One reporting quirk worth knowing: after a reflink dedupe, `du` still reports
the old size, because it counts every reflinked file at full size even though
the space really has come back. `df` shows the truth. After a *hardlink* dedupe
`du` drops, because it counts a shared inode once.

## WebAssembly and Embedded Targets

Aether supports cross-compilation to platforms without pthreads or POSIX APIs via the `PLATFORM` Makefile variable:

```bash
# Build for WebAssembly (requires Emscripten SDK)
make stdlib PLATFORM=wasm
# Or force cooperative mode on native for testing:
make stdlib EXTRA_CFLAGS="-DAETHER_NO_THREADING"

# Build for embedded ARM (syntax-check only, requires arm-none-eabi-gcc)
make ci-embedded

# Docker-based cross-compilation (no local toolchain needed):
make docker-ci-wasm        # Emscripten + Node.js execution
make docker-ci-embedded    # ARM Cortex-M4 syntax-check
```

On threadless platforms, the cooperative scheduler (`aether_scheduler_coop.c`) replaces the multi-core scheduler. All actors run on a single thread via `aether_scheduler_poll()`. Multi-actor programs work correctly, messages are processed cooperatively during `wait_for_idle()`.

Stdlib modules that depend on filesystem or networking return errors gracefully (NULL, 0, -1). Console I/O (`print`, `println`) always works.

### ESP32 (Xtensa)

The generated C builds as an [ESP-IDF](https://docs.espressif.com/projects/esp-idf/) component for the ESP32 (the chip on boards such as the ESP32-2432S028R "cheap yellow display"): ESP-IDF's `xtensa-esp32-elf-gcc` compiles it with the runtime, using the cooperative scheduler, and the generated C supplies the `app_main()` entry point ESP-IDF calls. `tests/esp32/project/` is a working project; its `main/CMakeLists.txt` lists the runtime sources and the settings an ESP32 needs, notably smaller scheduler tables (`MAX_CORES=1 QUEUE_SIZE=64 SCHEDULER_DRAIN_BATCH=32 MAX_ACTORS_PER_CORE=256`; at the defaults they need about 10 MB, against roughly 320 KB of DRAM).

```bash
make ci-esp32   # needs podman or docker; pulls espressif/idf
```

builds a few programs (hello-world, a stateful actor, an actor pipeline, ping-pong) into firmware and boots each in Espressif's QEMU, checking the console output. A program is about 150 KB of firmware. Not yet covered: threads (FreeRTOS has pthreads, so the multicore scheduler is a candidate), the filesystem and networking, and real hardware.

## Troubleshooting

### Build Failures

**"Aether compiler not found" (Windows)**
- Open a new terminal after changing `PATH`: a terminal keeps the `PATH` it started with.
- In PowerShell, `Get-Command ae, aetherc` should list both from the same `bin` folder (in cmd, `where ae aetherc`; in PowerShell `where` is `Where-Object`, not that program).
- `ae version` names the `aetherc` it will run; a different folder from `ae`'s means another install comes first.

**"gcc: command not found" (Windows)**
- A release `ae` finds or downloads its C compiler itself (see [Windows](#windows) above), so this comes from a source build.
- Building from source, work in the "MSYS2 MinGW 64-bit" shell, not plain PowerShell; `gcc --version` there should show MinGW-w64 GCC.

**"pthread.h: No such file or directory"**
- Linux: the C library's development headers are missing: `build-essential` brings them on Debian and Ubuntu (`libc6-dev`), and the other distributions' packages in the table under [From a clone](#from-a-clone-with-installsh) do too
- Windows: The Aether runtime uses Win32 threads natively, no pthread library needed

**A function from the standard library is undefined**
- `ae run` reads the standard library of the installed toolchain: run `ae version`, and `ae upgrade` when it names a newer release.

**Test failures (building from source)**
- Run `make test` for unit tests, `make test-ae` for integration tests
- Check for port conflicts if network tests fail (port 8080)

### Quick tips when you hit trouble

1. Building from source and anything looks stale: rebuild with `make clean && make`.
2. On Windows, launch `ae` from a directory where your user can write (the first run downloads GCC into `~\.aether\`).
3. Inside an actor body, `state` is a reserved keyword, pick a different local-variable name; outside actor bodies it has no special meaning.

### Platform-Specific Notes

**macOS:**
- May need `xcode-select --install` for command line tools
- CI builds and tests with Apple Clang from the command line tools (which also answers to `gcc`); Homebrew GCC (`brew install gcc`) is optional
- Apple Silicon: the runtime starts one scheduler thread per CPU, performance and efficiency cores both (up to 16), at the highest quality-of-service class; macOS decides which cores they run on
- Thread affinity is advisory on macOS; occasional benchmark variance is normal

**Linux:**
- Kernel 4.14+ recommended for full NUMA support
- AddressSanitizer may require `gcc-multilib` on some distributions
- Each scheduler thread is bound to one of the CPUs the process may use (its `taskset` or cpuset mask), and a container's CPU quota limits how many threads start

**Windows:**
- Pre-built binaries work in any terminal (PowerShell, CMD, Windows Terminal)
- With no GCC on `PATH`, `ae` downloads one on the first build; see [Windows](#windows) for what that runtime leaves out
- The runtime uses Win32 threads natively, no pthreads library required
- Each scheduler thread gets an ideal processor (`SetThreadIdealProcessor`), a hint: Windows keeps it there and moves it when another program is using that CPU
- **Building from source:** Use MSYS2 MinGW 64-bit shell with `make ae`
