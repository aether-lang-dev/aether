/* ae_cross.c — cross-compilation via a zig cc backend (#1105).
 *
 * Split out of ae.c (#1221): this is the hottest edit cluster in the
 * driver (#1208/#1216/#1218/#1220 all live here), and as part of the
 * single 8.5k-line TU every edit recompiled all of it. Code moved
 * verbatim; the three entry points cmd_build uses are declared in
 * ae_internal.h, everything else stays static to this file.
 */

#include "ae_internal.h"
#include "ae_line.h"
#include "ae_sha256.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>    /* strcasecmp: POSIX puts it here, not in <string.h> */
#endif
#include <sys/stat.h>   /* sysroot completeness probe, below */
#include <unistd.h>     /* getpid: the per-process temp name beside a cache slot */
#ifdef _WIN32
#  include <process.h>
#  ifndef getpid
#    define getpid _getpid
#  endif
#else
#  include <unistd.h>
#endif

/* ------------------------------------------------------------------ *
 *  Cross-compilation via a zig cc backend (#1105)
 *
 *  `ae build --target=<triple>` builds a foreign-target binary using
 *  zig as a self-contained cross-compiler: zig bundles each target's
 *  libc, system headers and linker, so the Aether runtime and stdlib
 *  compile straight from source for the target. The platform backend
 *  (epoll vs kqueue, spawn_sandboxed_linux vs bsd) is chosen by the
 *  compile-time __linux__ / __APPLE__ macros zig predefines for the
 *  target, so one source set serves every target with no per-host
 *  file selection.
 *
 *  PR 1 scope: dependency-free programs. Stdlib modules whose C code
 *  needs an external library we cannot yet cross-build (openssl,
 *  nghttp2, zlib, pcre2) are left out of the compile set, and a
 *  program importing one is rejected up front with a clear message.
 *  Networking / crypto / compression / regex cross builds are the
 *  documented follow-up. Native builds are entirely unaffected.
 * ------------------------------------------------------------------ */

/* Recognised spellings of the iOS targets, arch aliases included, matching the
 * arm64-/amd64- tolerance the zig arms already have. Device and simulator are
 * separate targets, not a flag on one target: they differ in SDK, in Mach-O
 * platform (IOS vs IOSSIMULATOR), and a binary for one will not load on the
 * other. */
static bool cross_target_is_ios_alias(const char* t) {
    return !strcmp(t, "aarch64-ios")           || !strcmp(t, "arm64-ios")           ||
           !strcmp(t, "aarch64-ios-simulator") || !strcmp(t, "arm64-ios-simulator") ||
           !strcmp(t, "x86_64-ios-simulator")  || !strcmp(t, "amd64-ios-simulator") ||
           !strcmp(t, "aarch64-ios-macabi")    || !strcmp(t, "arm64-ios-macabi")    ||
           !strcmp(t, "x86_64-ios-macabi")     || !strcmp(t, "amd64-ios-macabi");
}

/* Mac Catalyst ("macabi") is a third Apple platform alongside device and
 * simulator, not a variant of either: an iOS-derived UIKit app built against
 * the MACOS SDK and run on a Mac. It therefore pairs an -ios<ver>-macabi
 * triple with `xcrun --sdk macosx`, which is why the SDK cannot be derived
 * from the "-ios" in the triple alone. aether-ui builds and pixel-tests its
 * UIKit backend on Catalyst, so this is the triple its CI actually links. */
static bool cross_target_is_macabi(const char* t) {
    return t && strstr(t, "-macabi") != NULL;
}

/* Compose the clang triple for an iOS alias, e.g. "arm64-apple-ios15.0" or
 * "x86_64-apple-ios15.0-simulator". The deployment target is part of the
 * triple — that is how clang stamps LC_BUILD_VERSION minos — so it has to be
 * decided here rather than added as a separate flag. AETHER_IOS_MIN overrides
 * the default for a project that must support older devices, or that needs a
 * newer floor to use a newer SDK symbol.
 *
 * NB the returned pointer is into a static buffer, unlike the string literals
 * every other arm returns: one resolved target per build is the only use, and
 * a second call for a different iOS alias would overwrite the first result. */
#define CROSS_IOS_MIN_DEFAULT "15.0"
/* Catalyst's floor is its own, and it differs by ARCH. The macabi ABI does not
 * exist before iOS 13.1, so that is the x86_64 floor. arm64 Catalyst did not
 * exist until Apple Silicon: clang silently RAISES any lower arm64 -macabi
 * request to 14.0, so asking for 13.1 there produces a binary stamped 14.0 and
 * a triple that does not describe its own output. Ask for what will actually
 * be stamped. */
#define CROSS_MACABI_MIN_DEFAULT     "13.1"  /* x86_64 */
#define CROSS_MACABI_ARM64_MIN_DEFAULT "14.0"  /* arm64 — Apple Silicon floor */
static const char* cross_ios_triple(const char* t) {
    static char triple[64];
    bool macabi = cross_target_is_macabi(t);
    const char* arch = (!strncmp(t, "x86_64", 6) || !strncmp(t, "amd64", 5))
                       ? "x86_64" : "arm64";
    bool is_x86 = !strcmp(arch, "x86_64");
    const char* minv = getenv("AETHER_IOS_MIN");
    if (!minv || !*minv) {
        minv = macabi ? (is_x86 ? CROSS_MACABI_MIN_DEFAULT
                                : CROSS_MACABI_ARM64_MIN_DEFAULT)
                      : CROSS_IOS_MIN_DEFAULT;
    }
    /* Exactly one of these suffixes applies — the alias list admits no target
     * that is both. */
    const char* variant = macabi ? "-macabi"
                        : (strstr(t, "-simulator") ? "-simulator" : "");
    snprintf(triple, sizeof(triple), "%s-apple-ios%s%s", arch, minv, variant);
    return triple;
}

/* Map an Aether target string to a zig `-target` triple. Returns NULL
 * for anything that isn't a supported cross triple (native / wasm /
 * unknown), which the caller treats as "not a cross build". */
const char* cross_target_to_zig(const char* t) {
    if (!t) return NULL;
    if (!strcmp(t, "aarch64-macos") || !strcmp(t, "arm64-macos"))  return "aarch64-macos-none";
    if (!strcmp(t, "x86_64-macos")  || !strcmp(t, "amd64-macos"))  return "x86_64-macos-none";
    if (!strcmp(t, "aarch64-linux") || !strcmp(t, "arm64-linux"))  return "aarch64-linux-gnu";
    if (!strcmp(t, "x86_64-linux")  || !strcmp(t, "amd64-linux"))  return "x86_64-linux-gnu";
    /* musl Linux (Tier A — self-contained): zig bundles musl, and links it
     * statically by default, so these need no sysroot and produce a binary
     * with no libc version floor. That is the difference worth naming: a gnu
     * build carries the GLIBC symbol version of whatever built it and refuses
     * to start on an older distro, while the musl artifact runs on any Linux
     * of the same architecture.
     *
     * Separate target names rather than a flag on the gnu ones, because the
     * two produce genuinely different artifacts and the choice belongs to
     * whoever is publishing them. Everything downstream is unchanged: zig
     * predefines __linux__ for musl exactly as for gnu, so the runtime's
     * epoll/spawn_sandboxed_linux selection needs no musl case. */
    if (!strcmp(t, "aarch64-linux-musl") || !strcmp(t, "arm64-linux-musl")) return "aarch64-linux-musl";
    if (!strcmp(t, "x86_64-linux-musl")  || !strcmp(t, "amd64-linux-musl"))  return "x86_64-linux-musl";
    /* RISC-V 64 and LoongArch 64: the same self-contained musl route. zig
     * bundles musl for both, so they need no sysroot, and the static binary
     * runs under qemu-user with nothing else installed. RISC-V is rv64gc
     * (zig's baseline for riscv64-linux), LoongArch the LP64D ABI.
     * `loong64` is the name Go and Debian use. */
    if (!strcmp(t, "riscv64-linux-musl")) return "riscv64-linux-musl";
    if (!strcmp(t, "loongarch64-linux-musl") || !strcmp(t, "loong64-linux-musl")) return "loongarch64-linux-musl";
    /* Windows (Tier A — self-contained): zig bundles the full MinGW-w64 target
     * (CRT, Win32 headers, import libs), so no base sysroot, no --sysroot, no
     * CRT/libc dance — identical to the linux/macos arms. The runtime's _WIN32
     * guards (already exercised by native MSYS2 builds) compile against zig's
     * mingw-w64 bundle. cross_target_needs_sysroot stays false for windows. */
    if (!strcmp(t, "x86_64-windows")  || !strcmp(t, "amd64-windows")) return "x86_64-windows-gnu";
    if (!strcmp(t, "aarch64-windows") || !strcmp(t, "arm64-windows")) return "aarch64-windows-gnu";
    /* FreeBSD (Tier B): Zig 0.16 supplies its CRT/libc, but the remaining
     * system headers and libraries come from the FreeBSD 15 base sysroot.
     * State the ABI version so Zig's startup objects match that base. */
    if (!strcmp(t, "aarch64-freebsd") || !strcmp(t, "arm64-freebsd")) return "aarch64-freebsd.15.0";
    if (!strcmp(t, "x86_64-freebsd")  || !strcmp(t, "amd64-freebsd")) return "x86_64-freebsd.15.0";
    /* Android (Tier B, like FreeBSD): zig names the target but ships no
     * bionic, so the headers, the startup objects and the libc/libm/libdl
     * stubs come from an Android sysroot (aether-crossbuild's
     * fetch-android-sysroot.sh: the NDK's sysroot, lean). The API level is
     * the minimum Android the binary runs on: 29 (Android 10) unless
     * AETHER_ANDROID_API says otherwise. */
    if (!strcmp(t, "aarch64-linux-android") || !strcmp(t, "arm64-linux-android")
        || !strcmp(t, "aarch64-android") || !strcmp(t, "arm64-android")) {
        static char android_triple[64];
        const char* api = getenv("AETHER_ANDROID_API");
        if (!api || !*api) api = "29";
        snprintf(android_triple, sizeof(android_triple), "aarch64-linux-android.%s", api);
        return android_triple;
    }
    /* WebAssembly (Tier A — self-contained): zig bundles wasi-libc, so no
     * sysroot. NOTE this is the ZIG wasm path, and is deliberately distinct
     * from bare `--target=wasm`, which routes to Emscripten (`emcc`) and stays
     * as it is: emcc supplies a JS host, a DOM/filesystem shim and its own
     * pthread emulation, which is a different product from a self-contained
     * `.wasm` a WASI runtime loads. Neither supersedes the other, so they are
     * selected by different target names rather than one silently changing
     * backend.
     *
     * wasm32-freestanding is deliberately NOT mapped. It ships no libc, so
     * the emitted C cannot even be compiled to an object: `--emit=obj` dies on
     * `fatal error: 'stdio.h' file not found` (the generated C includes it
     * unconditionally). Offering a target whose only working mode is
     * `--emit=csrc` — which produces the same target-neutral bytes as every
     * other target anyway — would advertise support that does not exist. */
    if (!strcmp(t, "wasm32-wasi")   || !strcmp(t, "wasm-wasi"))  return "wasm32-wasi";
    /* iOS (Tier C — Apple toolchain, NOT zig): zig bundles no Apple SDK, and
     * the iOS SDK is Xcode-licensed so it cannot be redistributed the way the
     * musl/mingw bundles are. There is therefore no self-contained path here;
     * these triples route to `xcrun clang` instead. The returned string IS the
     * clang -target triple, deployment target included, and the backend is
     * selected off the "-apple-" in it rather than a parallel flag, so the
     * rest of the cross pipeline stays single-triple-driven. */
    if (cross_target_is_ios_alias(t)) return cross_ios_triple(t);
    return NULL;
}

/* The two defines every WASI compile needs, as one string so the obj and exe
 * paths cannot drift apart.
 *
 * WASI's setjmp.h #errors out unless exception handling is declared
 * ("Setjmp/longjmp support requires Exception handling support"), and the
 * runtime's panic path includes it unconditionally. _WASI_EMULATED_SIGNAL is
 * needed for the same reason the panic guard exists: WASI has no POSIX signal
 * API. CI passed both by hand (ci.yml "Verify WASI panic runtime"); the build
 * now supplies them itself, so `ae build --target=wasm32-wasi` needs nothing
 * on the command line. */
#define AETHER_WASI_DEFINES "-D_WASI_EMULATED_SIGNAL -D__wasm_exception_handling__=1"

/* Extra defines for a wasi EXECUTABLE link (not needed for csrc/obj, which
 * never compile the runtime). AETHER_NO_THREADING belts-and-braces the
 * __wasi__ arm now in aether_optimization_config.h: the capability header is
 * the authority, but a TU that somehow misses it still gets the threadless
 * path rather than a stub-backed hang. */
#define AETHER_WASI_EXE_DEFINES "-DAETHER_NO_THREADING"

/* True if the resolved zig triple is a WASI target. */
static bool cross_target_is_wasi(const char* ztriple) {
    return ztriple && strstr(ztriple, "wasi") != NULL;
}

/* True when `triple` (a cross_target_to_zig result) names an Apple target that
 * must be driven by the Xcode toolchain rather than zig: the clang iOS triples
 * cross_ios_triple composes, which are the only ones spelled "-apple-". */
bool cross_target_uses_xcode(const char* triple) {
    return triple && strstr(triple, "-apple-") != NULL;
}

/* True when `triple` names ANY Apple platform, so the artifact is Mach-O and
 * links as one (-dynamiclib, an install name, Apple ld's strip spellings),
 * whichever driver builds it. Every spelling counts: zig's macOS triples are
 * `aarch64-macos-none` and carry no "-apple-", and taking only "-apple-" sent
 * a macOS dylib linked on Linux or FreeBSD through the ELF arm with no install
 * name, so zig recorded the -o path as its id. Both zig (`-macos`, `-ios`) and
 * clang (`-apple-`, `-darwin`) forms, and the other Apple OS names, so a
 * triple added later is not missed the same way. */
bool cross_target_is_apple(const char* triple) {
    if (!triple) return false;
    static const char* const spellings[] = {
        "-apple-", "-macos", "-darwin", "-ios", "-tvos", "-watchos",
        "-visionos", "-xros",
    };
    for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++)
        if (strstr(triple, spellings[i])) return true;
    return false;
}

/* The macOS deployment minimum a zig macOS cross build is stamped with
 * (LC_BUILD_VERSION minos). Named explicitly because zig's default is its own
 * newest supported release (15.0 for zig 0.16/0.17), not the host's and not
 * anything ae chose: a library built that way refused to load on anything
 * older. 13.0 (Ventura) is the documented floor (docs/build-system.md): an
 * explicit choice that reaches back further than zig's default, and the one a
 * Swift package declaring `.macOS(.v13)` can link.
 * AETHER_MACOS_MIN overrides it, as AETHER_IOS_MIN does for iOS; only digits
 * and dots are taken, since the value goes into the compiler's -target. */
#define CROSS_MACOS_MIN_DEFAULT "13.0"
static const char* cross_macos_min(void) {
    const char* v = getenv("AETHER_MACOS_MIN");
    if (!v || !*v) return CROSS_MACOS_MIN_DEFAULT;
    for (const char* c = v; *c; c++) {
        if (!((*c >= '0' && *c <= '9') || *c == '.')) {
            fprintf(stderr, "Warning: ignoring AETHER_MACOS_MIN=%s (want a version "
                            "like 13.0); using %s\n", v, CROSS_MACOS_MIN_DEFAULT);
            return CROSS_MACOS_MIN_DEFAULT;
        }
    }
    return v;
}

/* Resolve an SDK name to its filesystem root via `xcrun --show-sdk-path`.
 * Asking xcrun rather than hardcoding /Applications/Xcode.app/... is what
 * makes this work with a relocated Xcode, a beta Xcode, or a DEVELOPER_DIR
 * override — all of which are normal on a machine that ships iOS apps.
 * Returns false when Xcode is absent or only the Command Line Tools are
 * installed (which carry no iPhoneOS SDK). */
static bool cross_apple_sdk_path(const char* sdk, char* out, size_t osz) {
    if (!sdk || !out || osz == 0) return false;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "xcrun --sdk %s --show-sdk-path 2>/dev/null", sdk);
    FILE* p = popen(cmd, "r");
    if (!p) return false;
    out[0] = '\0';
    if (!fgets(out, (int)osz, p)) { pclose(p); return false; }
    int rc = pclose(p);
    size_t n = strlen(out);
    while (n && (out[n-1] == '\n' || out[n-1] == '\r')) out[--n] = '\0';
    return rc == 0 && n > 0;
}

/* The `xcrun --sdk` name for an Apple triple. Device and simulator are
 * different SDKs with different libSystem stubs, so this cannot be derived
 * from the architecture alone. */
/* The compile-time `target.os` / `target.arch` a cross build must see (#2573
 * follow-up): `when target.arch == "riscv64"` is about the machine the program
 * runs on, not the one compiling it. Derived from the normalised zig triple,
 * so every alias spelling maps the same way, in the vocabulary the compiler's
 * own host defaults use (compiler/codegen/optimizer.c target_*_string):
 * os darwin|linux|freebsd|windows|wasm, arch x86_64|aarch64|riscv64|
 * loongarch64|wasm. iOS is darwin and Android is linux, matching the
 * __APPLE__ / __linux__ macros their compilers define. Returns 0 for native
 * or an unknown target (the compiler then keeps its host defaults). */
int cross_target_os_arch(const char* t, const char** os, const char** arch) {
    if (!t || !os || !arch) return 0;
    if (!strcmp(t, "wasm")) { *os = "wasm"; *arch = "wasm"; return 1; }
    const char* z = cross_target_to_zig(t);
    if (!z) return 0;
    /* The iOS triples are clang's (cross_ios_triple), which spell it arm64:
     * without that name an iOS build passed no target, and `when` saw the
     * host. */
    if (!strncmp(z, "aarch64", 7) || !strncmp(z, "arm64", 5)) *arch = "aarch64";
    else if (!strncmp(z, "x86_64", 6))      *arch = "x86_64";
    else if (!strncmp(z, "riscv64", 7))     *arch = "riscv64";
    else if (!strncmp(z, "loongarch64", 11)) *arch = "loongarch64";
    else if (!strncmp(z, "wasm", 4))        *arch = "wasm";
    else return 0;
    if (strstr(z, "macos") || strstr(z, "ios") || strstr(z, "apple")) *os = "darwin";
    else if (strstr(z, "linux"))   *os = "linux";
    else if (strstr(z, "freebsd")) *os = "freebsd";
    else if (strstr(z, "windows")) *os = "windows";
    else if (strstr(z, "wasi") || strstr(z, "wasm")) *os = "wasm";
    else return 0;
    return 1;
}

/* `when target.platform` for a cross target: target.os, with iOS told from
 * macOS and Android from Linux. Mac Catalyst is "ios": a UIKit app, which is
 * what Apple's TargetConditionals say too (TARGET_OS_IOS). NULL where
 * cross_target_os_arch knows no OS. */
const char* cross_target_platform(const char* t) {
    const char* os = NULL;
    const char* arch = NULL;
    if (!cross_target_os_arch(t, &os, &arch)) return NULL;
    if (strstr(t, "android")) return "android";
    if (!strcmp(os, "darwin")) return strstr(t, "ios") ? "ios" : "macos";
    return os;
}

const char* cross_apple_sdk(const char* triple) {
    if (!cross_target_uses_xcode(triple)) return NULL;
    /* Catalyst is checked first: its triple carries "-ios" like the device
     * arm, but it builds against the macOS SDK. Testing "-simulator" or
     * "-ios" ahead of it would send it to the wrong SDK and fail the link
     * on missing UIKit-for-macabi stubs. */
    if (cross_target_is_macabi(triple)) return "macosx";
    return strstr(triple, "-simulator") ? "iphonesimulator" : "iphoneos";
}

/* Resolve the compiler and archiver command prefixes for a target, so every
 * compile / archive / link below is composed against these strings rather than
 * a literal "zig cc". The Apple path is then a different DRIVER, not a
 * different code path — the object loop, the archive step and the link step
 * stay shared.
 *
 * Apple targets shell to the Xcode toolchain via xcrun, which resolves the
 * right clang and ar for the selected SDK. -isysroot is mandatory: without it
 * clang finds the host macOS headers and silently builds for the wrong
 * platform. `ar_out` may be NULL when the caller only compiles.
 * Returns false (having printed the reason) if the Apple SDK cannot be found. */
static bool cross_toolchain(const char* ztriple, char* cc_out, size_t cc_sz,
                            char* ar_out, size_t ar_sz) {
    if (cross_target_uses_xcode(ztriple)) {
        const char* sdk = cross_apple_sdk(ztriple);
        char sysroot[2048];
        if (!cross_apple_sdk_path(sdk, sysroot, sizeof(sysroot))) {
            fprintf(stderr,
                "Error: could not locate the %s SDK (xcrun --sdk %s --show-sdk-path failed).\n"
                "  Cross-compiling for iOS needs Xcode, not just the Command Line Tools:\n"
                "    sudo xcode-select -s /Applications/Xcode.app/Contents/Developer\n",
                sdk, sdk);
            return false;
        }
        snprintf(cc_out, cc_sz, "xcrun --sdk %s clang -target %s -isysroot \"%s\"",
                 sdk, ztriple, sysroot);
        if (ar_out) snprintf(ar_out, ar_sz, "xcrun --sdk %s ar", sdk);
        return true;
    }
    /* A zig macOS triple gets its deployment minimum spelled into it
     * (`aarch64-macos.13.0-none`), which is how zig stamps minos. */
    const char* macos = strstr(ztriple, "-macos-");
    if (macos) {
        snprintf(cc_out, cc_sz, "zig cc -target %.*s-macos.%s-%s",
                 (int)(macos - ztriple), ztriple, cross_macos_min(),
                 macos + strlen("-macos-"));
    } else {
        snprintf(cc_out, cc_sz, "zig cc -target %s", ztriple);
    }
    if (ar_out) snprintf(ar_out, ar_sz, "zig ar");
    return true;
}

/* True if `t` is a cross target that needs a base sysroot for system headers
 * and platform libraries (via AETHER_SYSROOT). Tier A (macos/linux) is
 * self-contained; Tier B (freebsd) is not. */
static bool cross_target_needs_sysroot(const char* t) {
    if (!t) return false;
    return strstr(t, "freebsd") != NULL || strstr(t, "android") != NULL;
}

/* Android: point zig at the sysroot's bionic through a libc file (ZIG_LIBC,
 * inherited by every zig cc this process runs), since zig cannot provide a
 * libc for the target itself, and return the -L flags for the API level's
 * libc/libm/libdl stubs. `ztriple` is "<cpu>-linux-android.<api>". Prints the
 * fix and returns false if the sysroot is missing or is not an Android one. */
static bool cross_android_setup(const char* ztriple, const char* sr,
                                char* flags, size_t fsz) {
    char cpu[32], api[16];
    const char* dash = strchr(ztriple, '-');
    const char* dot = strrchr(ztriple, '.');
    if (!dash || !dot || (size_t)(dash - ztriple) >= sizeof(cpu)) return false;
    snprintf(cpu, sizeof(cpu), "%.*s", (int)(dash - ztriple), ztriple);
    snprintf(api, sizeof(api), "%s", dot + 1);
    char libdir[1024], probe[1100];
    snprintf(libdir, sizeof(libdir), "%s/usr/lib/%s-linux-android", sr, cpu);
    snprintf(probe, sizeof(probe), "%s/%s/libc.so", libdir, api);
    struct stat st;
    if (stat(probe, &st) != 0) {
        fprintf(stderr,
            "Error: AETHER_SYSROOT=%s has no bionic for %s at API %s (no\n"
            "  usr/lib/%s-linux-android/%s/libc.so). Fetch the Android sysroot with\n"
            "  aether-crossbuild:\n"
            "    ./scripts/fetch-android-sysroot.sh %s %s\n"
            "  then point AETHER_SYSROOT at <crossbuild>/bases/%s-android%s\n"
            "  (or set AETHER_ANDROID_API to a level the sysroot has).\n",
            sr, cpu, api, cpu, api, cpu, api, cpu, api);
        return false;
    }
    /* zig reads it back: in ae's private temp directory (#3745). */
    const char* tmp = ae_private_temp_dir();
    if (!tmp) return false;
    static char libc_file[1200];
    snprintf(libc_file, sizeof(libc_file), "%s/aether-zig-libc-%s-android%s.txt",
             tmp, cpu, api);
    FILE* f = fopen(libc_file, "w");
    if (!f) {
        fprintf(stderr, "Error: cannot write the zig libc file %s\n", libc_file);
        return false;
    }
    fprintf(f, "include_dir=%s/usr/include\n", sr);
    fprintf(f, "sys_include_dir=%s/usr/include/%s-linux-android\n", sr, cpu);
    fprintf(f, "crt_dir=%s/%s\n", libdir, api);
    /* bionic's crtbegin and crtend sit beside its crt objects. zig 0.17
     * requires this field for every Linux target, Android included, and
     * reads its old name gcc_dir as well, which 0.16 knows it by; 0.17 also
     * requires every field present, darwin_sdk_dir among them. */
    fprintf(f, "gcc_dir=%s/%s\n", libdir, api);
    fprintf(f, "msvc_lib_dir=\nkernel32_lib_dir=\ndarwin_sdk_dir=\n");
    fclose(f);
#ifdef _WIN32
    _putenv_s("ZIG_LIBC", libc_file);   /* MinGW has no setenv */
#else
    setenv("ZIG_LIBC", libc_file, 1);
#endif
    /* Android only runs position-independent executables, so every object
     * that goes into one (libaether.a's included) is compiled -fPIC. */
    snprintf(flags, fsz, "-fPIC -L%s/%s -L%s", libdir, api, libdir);
    return true;
}

/* Locate the authoritative source MANIFEST and the base directory its
 * entries are relative to. Dev tree: <root>/build/MANIFEST (entries
 * relative to <root>). Installed: <root>/share/aether/MANIFEST
 * (entries relative to <root>/share/aether). Returns false if neither
 * exists. */
static bool cross_find_manifest(char* manifest, size_t msz,
                                char* base, size_t bsz) {
    snprintf(manifest, msz, "%s/build/MANIFEST", tc.root);
    if (path_exists(manifest)) { snprintf(base, bsz, "%s", tc.root); return true; }
    snprintf(manifest, msz, "%s/share/aether/MANIFEST", tc.root);
    if (path_exists(manifest)) {
        /* tc.root is PATH_MAX-ish and bsz is the same size, so the suffix can
           push the result past the destination. Bound the root explicitly so
           the composed path provably fits rather than silently truncating. */
        int n = snprintf(base, bsz, "%.*s/share/aether",
                         (int)(bsz - sizeof("/share/aether")), tc.root);
        if (n < 0 || (size_t)n >= bsz) { return false; }
        return true;
    }
    return false;
}

/* Read MANIFEST into `out`, one absolute source path per entry, for
 * every link-suitable source. Returns the count (capped at `max`), or
 * -1 on error (unreadable manifest). `zig cc -c` emits only one object
 * when handed several sources at once, so the caller compiles each path
 * individually.
 *
 * Every runtime/stdlib source compiles for a cross target with no
 * external library: each openssl / nghttp2 / zlib / pcre2 dependency is
 * behind an AETHER_HAS_* guard that falls to a graceful "unavailable"
 * stub when the macro is undefined (which it is here). So we build the
 * full set, archive it, and let the final link pull only the objects the
 * program references, exactly as a native `-laether` link against the
 * complete libaether.a does. Library-backed features (TLS, real crypto,
 * zlib, HTTP/2) then report unavailable at runtime on the target,
 * exactly like a native build on a host without those libraries, while
 * pure helpers such as base64 (std.encoding) keep working. std.regex and
 * std.yaml are the exceptions: their libraries are vendored (#1389's
 * std/regex/pcre2/ and std/yaml/libfyaml/, compiled by the
 * aether_pcre2_vendored.c and aether_libfyaml_vendored.c TUs in this same
 * list), so they work on every cross target with no sysroot (std.yaml on
 * every one but wasi and iOS). */
#define CROSS_SRC_PATH_MAX 1024
static int cross_collect_core_list(char out[][CROSS_SRC_PATH_MAX], int max,
                                   const char* manifest, const char* base) {
    FILE* f = fopen(manifest, "r");
    if (!f) return -1;
    int count = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f) && count < max) {
        size_t n = strlen(line);
        while (n && (line[n-1] == '\n' || line[n-1] == '\r' ||
                     line[n-1] == ' '  || line[n-1] == '\t')) line[--n] = '\0';
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#') continue;                 /* comment / blank */
        size_t plen = strlen(p);
        if (plen < 2 || strcmp(p + plen - 2, ".c") != 0) continue;
        int need = snprintf(out[count], CROSS_SRC_PATH_MAX, "%s/%s", base, p);
        if (need < 0 || need >= CROSS_SRC_PATH_MAX) {
            /* A truncated source path would compile the wrong file or
             * fail obscurely at the C compiler; skip it loudly instead. */
            fprintf(stderr, "Warning: source path too long, skipped: %s/%s\n", base, p);
            continue;
        }
        count++;
    }
    fclose(f);
    return count;
}

/* Substitute the COOPERATIVE scheduler for the multicore one, in place.
 *
 * The MANIFEST names runtime/scheduler/multicore_scheduler.c, which is right
 * for every threaded target and wrong for wasi. wasi has no usable threads,
 * and — because zig's wasi-libc resolves pthread_create to a stub that returns
 * EAGAIN rather than leaving it undefined — the threaded build LINKS and then
 * hangs on scheduler_start()'s readiness barrier. Selecting the right source
 * set is therefore the fix; there is no link error to fall back on.
 *
 * This mirrors what the Emscripten backend already does: build_wasm_cmd() in
 * ae.c compiles aether_scheduler_coop.c and deliberately omits
 * multicore_scheduler.c. aether_scheduler_coop.c implements the same
 * scheduler_* API surface, so the swap is a drop-in.
 *
 * The io pollers are left alone: aether_io_poller_poll.c is the fallback wasi
 * selects, it compiles clean for wasm32, and its registration path is inert
 * when nothing registers a descriptor.
 *
 * Returns the new count (unchanged unless the swap applied). */
static int cross_use_coop_scheduler(char srcs[][CROSS_SRC_PATH_MAX], int count,
                                    const char* base) {
    for (int i = 0; i < count; i++) {
        const char* bn = strrchr(srcs[i], '/');
        bn = bn ? bn + 1 : srcs[i];
        if (strcmp(bn, "multicore_scheduler.c") != 0) continue;
        int need = snprintf(srcs[i], CROSS_SRC_PATH_MAX,
                            "%s/runtime/scheduler/aether_scheduler_coop.c", base);
        if (need < 0 || need >= CROSS_SRC_PATH_MAX) {
            fprintf(stderr, "Error: cooperative scheduler path too long.\n");
            return -1;
        }
        return count;
    }
    /* Not in the manifest at all: nothing to swap, and nothing to warn about
     * either — a manifest without the multicore scheduler is already
     * threadless. */
    return count;
}

/* Scan a program's (transitive) imports via `aetherc --emit=inspect`.
 * If it uses a stdlib module with library-backed features that are not
 * cross-built (so they report "unavailable" at runtime on the target),
 * write the module name to `which` and return true. Used to warn, not
 * to block: the program still builds and the non-library parts still
 * work. On inspect failure returns false (no warning). */
bool cross_uses_unsupported_module(const char* file, char* which, size_t wsz) {
    static char out[65536];
    if (aetherc_capture_stdout("--emit=inspect", file, NULL, out, sizeof(out)) != 0)
        return false;
    static const char* mods[] = {
        /* std.regex and std.yaml are NOT here: their libraries are vendored
         * (#1389), so cross builds get them with no sysroot — nothing to
         * warn about. */
        "std.http", "std.net", "std.cryptography", "std.zlib",
        "std.encoding", NULL   /* base64 in std.encoding is openssl-backed */
    };
    for (int i = 0; mods[i]; i++) {
        if (strstr(out, mods[i])) { snprintf(which, wsz, "%s", mods[i]); return true; }
    }
    return false;
}

/* Execute a full cross build: compile the dependency-free core to
 * per-file objects, archive them, then link the program against the
 * archive. Linking against an archive (rather than force-linking every
 * runtime object into the image) reproduces a native `-laether` link's
 * on-demand object pulling: an object is pulled only when the program
 * references one of its symbols. That is what lets a user program define
 * a top-level function named like an *unreferenced* runtime global
 * (e.g. `describe`, `notify`, `event` in aether_host.c) without a
 * duplicate-symbol clash, exactly as a native build allows. Returns 0
 * on success, non-zero (with a diagnostic) otherwise. POSIX host only.
 *
 * Feature defines mirror the runtime archive's normal Makefile CFLAGS:
 * AETHER_HAS_SANDBOX is the only one not auto-derived by
 * aether_optimization_config.h (filesystem / networking / threading
 * default on when no AETHER_NO_* is passed). The external-library macros
 * (AETHER_HAS_OPENSSL / _ZLIB / _NGHTTP2) are deliberately left
 * undefined so their stub paths compile, matching the excluded sources.
 * AETHER_HAS_PCRE2 is the exception: it is always on, backed either by a
 * CROSSBUILD_SYSROOT's real libpcre2-8 or by the vendored engine
 * (AETHER_VENDOR_PCRE2) — see the fallback after the sysroot probe. */
/* Grow *buf to hold at least `need` bytes, doubling. Same shape as
 * include_flags_grow in ae.c, and for the same reason: the cross-compile
 * command line scales with the install prefix and the module count, so any
 * fixed size is a limit someone eventually runs into with nothing they can do
 * about it. */
static bool cross_buf_reserve(char** buf, size_t* cap, size_t need) {
    if (need <= *cap) return true;
    size_t next = *cap ? *cap : 8192;
    while (next < need) next *= 2;
    char* bigger = (char*)realloc(*buf, next);
    if (!bigger) return false;
    *buf = bigger;
    *cap = next;
    return true;
}

/* printf into a heap buffer that grows to fit. Returns false only on OOM. */
static bool cross_cmd_fmt(char** buf, size_t* cap, const char* fmt, ...) {
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(*buf, *cap, fmt, ap);
        va_end(ap);
        if (w < 0) return false;
        if ((size_t)w < *cap) return true;
        if (!cross_buf_reserve(buf, cap, (size_t)w + 1)) return false;
    }
}

/* #1648 part (2), obj slice: compile ONE generated .c to a target-format
 * object with `zig cc -target <t> -c`, and stop.
 *
 * Deliberately not run_cross_build with a flag. That function assembles the
 * whole runtime+stdlib source set, archives it into libaether.a and LINKS an
 * executable; --emit=obj wants none of that — the caller drops the .o into
 * their own build and links it themselves. What the two DO share is the
 * compile-side flag shape, so this mirrors it exactly: the same --sysroot
 * handling for Tier-B targets, the same -DMA_NO_COREAUDIO workaround for
 * macos, and the same include flags.
 *
 * What it deliberately omits is the link tail (fbsd_link, *_platform_libs,
 * crossbuild_libs): those name libraries, and nothing is being linked. The
 * Tier-2 CROSSBUILD_SYSROOT probe is likewise skipped — it exists to decide
 * which -l names the LINK gets. A consumer linking this object supplies its
 * own libaether.a and system libraries for the target, exactly as they do for
 * a native --emit=obj.
 */
/* Collect the wasm export flags for an --emit=lib link.
 *
 * Default: every `c_symbol` in the catalog aetherc emitted beside the .c —
 * the module already declares its own ABI, so the common case needs no flag.
 * The catalog is read rather than the source re-parsed because it is where
 * the aether_ mangling is already resolved: a caller names `hs_embed_new`,
 * the linker needs `aether_hs_embed_new`.
 *
 * `explicit_list` (from --export=/--exports=) REPLACES that set. A wasm
 * surface is often a deliberate subset of the full ABI — html-sanitizer
 * exports 16 of its 34 functions, omitting callback registrars that take C
 * function pointers and DOM-walk accessors a browser build does not need.
 * Replace rather than add, because "all minus some" cannot be expressed by
 * adding, and consumers enumerate the exact set they want.
 *
 * malloc/free are always exported: a wasm consumer needs them to pass strings
 * across the ABI, and every hand-rolled script this replaces did the same.
 *
 * Returns a malloc'd flag string, or NULL on allocation failure. */

/* `pfx` and the `n` bytes at `name`, then a newline, appended to a list
 * grown as needed. 0 when out of memory. */
static int export_name_append(char** out, size_t* len, size_t* cap,
                              const char* pfx, const char* name, size_t n) {
    size_t pl = strlen(pfx);
    size_t need = *len + pl + n + 2;
    if (need > *cap) {
        size_t ncap = *cap ? *cap : 1024;
        while (ncap < need) ncap *= 2;
        char* nb = realloc(*out, ncap);
        if (!nb) return 0;
        *out = nb;
        *cap = ncap;
    }
    memcpy(*out + *len, pfx, pl);
    *len += pl;
    memcpy(*out + *len, name, n);
    *len += n;
    (*out)[(*len)++] = '\n';
    (*out)[*len] = '\0';
    return 1;
}

/* The c_symbol of every entry in the catalog beside `c_file`, appended to
 * the list. 0 when out of memory. */
static int wasm_catalog_symbols(const char* c_file, char** out, size_t* len,
                                size_t* cap, int* n) {
    char jpath[2048];
    snprintf(jpath, sizeof(jpath), "%s", c_file);
    size_t jl = strlen(jpath);
    if (jl > 2 && strcmp(jpath + jl - 2, ".c") == 0) jpath[jl - 2] = '\0';
    strncat(jpath, ".catalog.json", sizeof(jpath) - strlen(jpath) - 1);

    FILE* f = fopen(jpath, "r");
    if (!f) return 1;
    char* line = NULL;
    size_t line_cap = 0;
    int got = 0, ok = 1;
    while (ok && (got = ae_read_line(f, &line, &line_cap)) > 0) {
        /* Line shape:  { ... "c_symbol": "aether_greet", ... }
         * Skip past the KEY's closing quote, then take the next quoted run —
         * that is the value. An earlier version advanced a fixed offset past
         * strstr's hit and landed inside the wrong quote pair, emitting
         * `--export=,` and failing the link with "unsupported linker arg". */
        const char* k = strstr(line, "\"c_symbol\"");
        if (!k) continue;
        const char* q = strchr(k + strlen("\"c_symbol\""), '"');
        if (!q) continue;
        const char* e = strchr(q + 1, '"');
        if (!e || e - q - 1 <= 0) continue;
        if (export_name_append(out, len, cap, "", q + 1, (size_t)(e - q - 1))) (*n)++;
        else ok = 0;
    }
    free(line);
    fclose(f);
    return ok && got >= 0;
}

/* Collect the export NAMES (mangled, no flag syntax) for a wasm --emit=lib,
 * one per line. Shared by both wasm backends: the zig path spells
 * them `-Wl,--export=<sym>` and the emcc path `-sEXPORTED_FUNCTIONS=_<sym>`,
 * but the SET is identical and deriving it twice would let them drift.
 *
 * See wasm_export_flags for why explicit_list replaces rather than extends
 * the catalog set.
 *
 * Returns the names in a string the caller frees, with their number in
 * *count; NULL when out of memory, after saying so. Any number of them, and
 * catalog lines of any length (#2537): an 8 KB list dropped the exports past
 * it, and a catalog line read in 2 KB pieces lost its export when the cut
 * fell in the `"c_symbol": "..."` pair. */
char* wasm_collect_export_names(const char* c_file, const char* explicit_list,
                                int* count) {
    size_t len = 0, cap = 1024;
    int n = 0;
    char* out = malloc(cap);
    int ok = out != NULL;
    if (ok) out[0] = '\0';

    if (ok && explicit_list && *explicit_list) {
        for (const char* tok = explicit_list; ok && *tok; ) {
            const char* end = strchr(tok, ',');
            if (!end) end = tok + strlen(tok);
            const char* s = tok;
            while (s < end && *s == ' ') s++;
            if (s < end) {
                size_t tl = (size_t)(end - s);
                const char* pfx = (tl >= 7 && strncmp(s, "aether_", 7) == 0) ? "" : "aether_";
                if (export_name_append(&out, &len, &cap, pfx, s, tl)) n++;
                else ok = 0;
            }
            tok = *end ? end + 1 : end;
        }
    } else if (ok) {
        ok = wasm_catalog_symbols(c_file, &out, &len, &cap, &n);
    }
    if (!ok) {
        free(out);
        fprintf(stderr, "Error: out of memory listing the wasm exports.\n");
        return NULL;
    }
    *count = n;
    return out;
}

/* The zig spelling of that set: -Wl,--export=<sym> per name, plus the
 * link flags a library needs. Returns a malloc'd string, NULL when out of
 * memory, after saying so. */
static char* wasm_export_flags(const char* c_file, const char* explicit_list) {
    int n;
    char* names = wasm_collect_export_names(c_file, explicit_list, &n);
    if (!names) return NULL;
    /* --no-entry: wasm-ld demands a `main` without it, which a library has
     * not got. --gc-sections keeps the module to what the exports reach.
     * malloc/free are always exported — a wasm consumer needs them to pass
     * strings across the ABI, as every hand-rolled script this replaces did. */
    static const char base[] = "-Wl,--no-entry -Wl,--gc-sections "
                               "-Wl,--export=malloc -Wl,--export=free";
    static const char each[] = " -Wl,--export=";
    size_t cap = sizeof(base) + strlen(names) + (size_t)n * (sizeof(each) - 1);
    char* out = malloc(cap);
    if (!out) {
        free(names);
        fprintf(stderr, "Error: out of memory listing the wasm exports.\n");
        return NULL;
    }
    size_t len = (size_t)snprintf(out, cap, "%s", base);
    for (char* line = strtok(names, "\n"); line; line = strtok(NULL, "\n"))
        len += (size_t)snprintf(out + len, cap - len, "%s%s", each, line);
    free(names);
    return out;
}

/* The optimisation and semantics flags of a cross compile: `base` (the -O
 * level, AETHER_WRAP_CFLAGS, AETHER_CLANG_DEPTH_CFLAGS), then the GCC flags
 * the native build gives a GCC (gcc_inline_budget_flags): the relation
 * limit (#3848), without which a float comparison beside a NaN can answer
 * wrong from -O1 up on a GCC cross compiler as on a native one, and the
 * inlining budget (#3779) on an optimising build. The cross compiler is
 * asked as the native one is, once, the answer kept by its identity; zig cc
 * and xcrun clang are Clang and take neither. */
/* printf into a new heap string; NULL when out of memory. */
static char* cross_strdup_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return NULL;
    char* out = malloc((size_t)n + 1);
    if (!out) return NULL;
    va_start(ap, fmt);
    vsnprintf(out, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return out;
}

static void cross_opt_flags(char* out, size_t outsz, const char* base, const char* cc_cmd,
                            bool optimize) {
    snprintf(out, outsz, "%s%s%s", base, ae_stack_check_cflags(),
             gcc_inline_budget_flags(cc_cmd, optimize));
}

int run_cross_compile_obj(const char* c_file, const char* obj_file,
                          bool optimize, const char* ztriple) {
    const char* user_cflags = get_cflags();
    /* `zig cc` emits DWARF by DEFAULT, even at -O2, and nothing here used to
     * pass -g0 -- so a cross artifact was overwhelmingly debug information
     * (measured: 97.4% of a two-function wasi library). --size asks for the
     * smallest artifact, so it takes -Oz and suppresses that debug info. */
    /* -Oz is safe here where it is not on the native path: zig bundles its
     * own clang, so the version is not the host compiler's to vary. */
    /* AETHER_WRAP_CFLAGS on all three: a cross build has to compute what the
     * native build computes, and `int` wrapping is part of the language rather
     * than of the host (#1957). AETHER_CLANG_DEPTH_CFLAGS too: zig cc and
     * xcrun clang are Clang, which refuses C nested past 256 brackets
     * unless told otherwise (#3574). */
    const char* base_opt = ae_build_size_mode() ? "-Oz -g0" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS
                         : (optimize ? "-O2" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS
                                     : "-O0 -g" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS);

    /* Same macos workaround as the link path: zig's bundled macOS SDK stubs
     * do not ship the Apple-licensed CoreAudio framework headers, so
     * miniaudio (always compiled into the runtime) must fall back to its null
     * backend or ANY macos cross-compile fails. */
    char feature_defs[512] = AETHER_REQUIRED_DEFINES;
    if (cross_target_is_apple(ztriple)) {
        strncat(feature_defs, " -DMA_NO_COREAUDIO",
                sizeof(feature_defs) - strlen(feature_defs) - 1);
    }
    if (cross_target_is_wasi(ztriple)) {
        strncat(feature_defs, " " AETHER_WASI_DEFINES,
                sizeof(feature_defs) - strlen(feature_defs) - 1);
    }

    /* Tier-B (FreeBSD) targets need the base sysroot for HEADERS here (the
     * -L is link-side, but harmless and kept so the flag string matches the
     * link path's shape). Same explicit -I as run_cross_build: for a FreeBSD
     * target `--sysroot` alone does not make zig cc search usr/include. */
    char sysroot_flag[3200];
    sysroot_flag[0] = '\0';
    if (cross_target_needs_sysroot(ztriple)) {
        const char* sr = getenv("AETHER_SYSROOT");
        if (!sr || !*sr) {
            if (strstr(ztriple, "android")) {
                fprintf(stderr,
                    "Error: target %s needs an Android sysroot, but AETHER_SYSROOT is unset.\n"
                    "  Fetch it with aether-crossbuild:\n"
                    "    ./scripts/fetch-android-sysroot.sh aarch64 29\n"
                    "  then: AETHER_SYSROOT=<crossbuild>/bases/aarch64-android29 ae build ... --target=aarch64-linux-android\n",
                    ztriple);
                return 1;
            }
            fprintf(stderr,
                "Error: target %s needs a FreeBSD base sysroot, but AETHER_SYSROOT is unset.\n"
                "  Provision the FreeBSD system headers with aether-crossbuild:\n"
                "    ./scripts/fetch-freebsd-base.sh <cpu> [major]   # e.g. x86_64 15\n"
                "  then: AETHER_SYSROOT=<crossbuild>/bases/<cpu>-freebsd[ver] ae build ... --target=%s\n",
                ztriple, ztriple);
            return 1;
        }
        if (strstr(ztriple, "android")) {
            if (!cross_android_setup(ztriple, sr, sysroot_flag, sizeof(sysroot_flag))) return 1;
        } else {
            snprintf(sysroot_flag, sizeof(sysroot_flag),
                     "--sysroot=%s -I%s/usr/include", sr, sr);
        }
    }

    char cc_cmd[3072];
    if (!cross_toolchain(ztriple, cc_cmd, sizeof(cc_cmd), NULL, 0)) return 1;
    char opt[256];
    cross_opt_flags(opt, sizeof(opt), base_opt, cc_cmd, optimize);

    char* cmd = NULL;
    size_t cmd_cap = 0;
    /* -I for the modules that declared a `@c_include` (#1986). */
    const char* ae_includes = get_aether_include_flags(c_file);
    if (!ae_includes) return 1;   /* out of memory, said */
    if (!cross_cmd_fmt(&cmd, &cmd_cap,
            "%s %s %s %s %s %s %s -c \"%s\" -o \"%s\"",
            cc_cmd, sysroot_flag, opt, feature_defs, user_cflags,
            tc_include_flags(), ae_includes,
            c_file, obj_file)) {
        fprintf(stderr, "Error: out of memory building the cross-compile command.\n");
        free(cmd);
        return 1;
    }
    if (tc.verbose) fprintf(stderr, "ae: %s\n", cmd);
    int rc = run_cmd_show_warnings(cmd);
    free(cmd);
    if (rc != 0) {
        fprintf(stderr, "Error: cross-compiling %s for %s failed.\n", c_file, ztriple);
        return 1;
    }
    return 0;
}

/* Read the raw `// aether-link: <tokens>` header codegen emits on the first
 * line of the generated C into `*out` (space-padded, e.g. " -lssl -lcrypto "),
 * a string the caller frees. Unlike ae.c's get_aether_link_flags(), this does
 * NOT drop the capability-managed tokens (-lssl/-lcrypto/-lpcre2-8/...): on
 * the cross path those are precisely the libs the CROSSBUILD_SYSROOT tier-2
 * probe must decide to link, so the raw set is what says "the program
 * actually imports this". Returns 1 if a header was found, 0 otherwise (in
 * which case `*out` is NULL and the caller links no optional tier-2 lib), -1
 * when out of memory, after saying so. The line is read whole: the callers'
 * 2 KB buffers cut a longer one, and a lib named past the cut was never
 * linked (#2536). */
static int cross_read_aether_link_raw(const char* c_file, char** out) {
    *out = NULL;
    if (!c_file) return 0;
    FILE* f = fopen(c_file, "r");
    if (!f) return 0;
    char* line = NULL;
    size_t line_cap = 0;
    int lines_read = 0, found = 0, got = 0;
    while (lines_read < 8 && (got = ae_read_line(f, &line, &line_cap)) > 0) {
        lines_read++;
        const char* p = strstr(line, "// aether-link:");
        if (!p) continue;
        p += strlen("// aether-link:");
        size_t n = strlen(p);
        char* hdr = malloc(n + 3);
        if (!hdr) { got = -1; break; }
        /* Pad with a leading+trailing space so a whole-token search
         * (" -lz ") never matches a substring (" -lzstd "). */
        hdr[0] = ' ';
        memcpy(hdr + 1, p, n);
        hdr[n + 1] = ' ';
        hdr[n + 2] = '\0';
        /* Strip the newline that rode in from the token span. */
        for (char* q = hdr; *q; q++) {
            if (*q == '\n' || *q == '\r') { *q = ' '; }
        }
        *out = hdr;
        found = 1;
        break;
    }
    free(line);
    fclose(f);
    if (got < 0) {
        fprintf(stderr, "Error: out of memory reading the @link flags in %s\n", c_file);
        return -1;
    }
    return found;
}

/* True if `link_hdr` (a space-padded token string) requests any of the
 * whitespace-separated `-l` names in `names` (e.g. "-lssl -lcrypto"). */
static int cross_link_wants(const char* link_hdr, const char* names) {
    if (!link_hdr || !link_hdr[0]) return 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", names);
    for (char* tok = strtok(buf, " "); tok; tok = strtok(NULL, " ")) {
        if (tok[0] != '-' || tok[1] != 'l') continue;   /* only -l names */
        char needle[128];
        snprintf(needle, sizeof(needle), " %s ", tok);
        if (strstr(link_hdr, needle)) return 1;
    }
    return 0;
}

/* ---- contrib.sqlite from the pinned amalgamation (#1372) ------------------
 *
 * A program importing contrib.sqlite asks for `-laether_sqlite -lsqlite3`.
 * For a foreign target there is no system libsqlite3 to satisfy that, and
 * before this the only source was a CROSSBUILD_SYSROOT staging both archives.
 * When none does, the veneer and the amalgamation that
 * scripts/fetch-sqlite-amalgamation.sh put in contrib/sqlite/amalgamation/
 * are compiled for the target here, so the binary carries SQLite and runs
 * where no libsqlite3 is installed.
 *
 * The amalgamation is a ~260k-line TU -- most of a minute per compile -- so
 * its object is kept in the ae cache (~/.aether/cache, AETHER_CACHE_DIR) in a
 * slot named for the target and a SHA-256 over everything that changes the
 * object: sqlite3.c, sqlite3.h, the compiler command and `zig version`, the
 * optimisation, PIC and sysroot flags, the user's cflags and the lock's
 * SQLITE_CFLAGS. A different input is a different slot, so a hit is always
 * the right object; a miss compiles and publishes. The veneer is small and
 * is compiled per build like the runtime. */

/* The `key` (SQLITE_CFLAGS=, LIBXMP_CFLAGS=) line of a lock file, quotes
 * stripped; "" when absent. A
 * string the caller frees, NULL when out of memory (after saying so). The
 * line is read whole (#2537): one past 1 KB was cut, its closing quote went
 * with the cut so the opening one stayed in the flags, and the flags past
 * the cut never reached the compile or the cache key. */
static char* cross_lock_cflags(const char* lock, const char* key) {
    char* out = NULL;
    FILE* f = fopen(lock, "r");
    if (f) {
        char* line = NULL;
        size_t cap = 0;
        int got;
        while ((got = ae_read_line(f, &line, &cap)) > 0) {
            size_t kl = strlen(key);
            if (strncmp(line, key, kl) != 0) continue;
            char* v = line + kl;
            size_t n = strlen(v);
            while (n && (v[n-1] == '\n' || v[n-1] == '\r')) v[--n] = '\0';
            if (n >= 2 && v[0] == '"' && v[n-1] == '"') { v[n-1] = '\0'; v++; }
            out = strdup(v);
            if (!out) got = -1;
            break;
        }
        free(line);
        fclose(f);
        if (got < 0) {
            fprintf(stderr, "Error: out of memory reading %s\n", lock);
            return NULL;
        }
    }
    if (!out && !(out = strdup(""))) {
        fprintf(stderr, "Error: out of memory reading %s\n", lock);
        return NULL;
    }
    return out;
}

static void cross_sha256_update_file(AeSha256* ctx, const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return;
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) ae_sha256_update(ctx, buf, n);
    fclose(f);
}

static void cross_sha256_update_str(AeSha256* ctx, const char* s) {
    ae_sha256_update(ctx, s, strlen(s));
    ae_sha256_update(ctx, "\n", 1);
}

/* The first line `<cc> version` prints, for the cache key: the zig release
 * decides the object as much as the flags do. "" if it cannot be run. */
static void cross_compiler_version(const char* cc_cmd, char* out, size_t osz) {
    out[0] = '\0';
    char cmd[3200];
    /* "zig cc -target T" -> "zig version"; an xcrun clang answers --version. */
    if (strncmp(cc_cmd, "zig cc", 6) == 0)
        snprintf(cmd, sizeof(cmd), "zig version 2>&1");
    else
        snprintf(cmd, sizeof(cmd), "%s --version 2>&1", cc_cmd);
    FILE* p = popen(cmd, "r");
    if (!p) return;
    if (fgets(out, (int)osz, p)) {
        size_t n = strlen(out);
        while (n && (out[n-1] == '\n' || out[n-1] == '\r')) out[--n] = '\0';
    }
    pclose(p);
}

/* Compile `src` to a cache slot `<cache>/<stem>-<tag>-<key>.o` unless the
 * slot is there already, and put the slot's path in `obj`. A compile goes to
 * `<slot>.tmp.<pid>` and is published atomically; when publishing is not
 * possible (a read-only cache) `obj` is the fresh file instead. Returns false,
 * having said why, when the compile fails. */
static bool vendored_cached_obj(const char* stem, const char* tag, const char* key,
                                const char* compile_fmt_prefix, const char* src,
                                char** cmd, size_t* cmd_cap,
                                char* obj, size_t obj_sz) {
    char slot[1400];
    snprintf(slot, sizeof(slot), "%s/%s-%s-%s.o", s_cache_dir, stem, tag, key);
    if (path_exists(slot)) {
        cache_touch(slot);
        snprintf(obj, obj_sz, "%s", slot);
        return true;
    }
    char tmp[1500];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", slot, (int)getpid());
    if (!cross_cmd_fmt(cmd, cmd_cap, "%s -c \"%s\" -o \"%s\"", compile_fmt_prefix, src, tmp)) {
        fprintf(stderr, "Error: out of memory building the %s compile command.\n", stem);
        return false;
    }
    if (run_cmd_show_warnings(*cmd) != 0) return false;
    if (cache_publish(tmp, slot) == 0) {
        cache_enforce_limit(slot, 0);
        snprintf(obj, obj_sz, "%s", slot);
    } else {
        snprintf(obj, obj_sz, "%s", tmp);
    }
    return true;
}

/* Compile contrib.sqlite's veneer and the (cached) amalgamation for `tag` --
 * a target triple, or "host" for a native build -- and append both objects,
 * quoted, to `link_objs`. With an `objdir` the veneer is compiled there per
 * build, as the cross build always did; without one (a native build, which
 * has no per-build object directory) the veneer is cached beside the
 * amalgamation, keyed on its source, the string header it includes and the
 * include flags too. Returns false, having said why, when the amalgamation
 * is missing or a compile fails. */
bool ae_vendored_sqlite(const char* base, const char* tag,
                        const char* cc_cmd, const char* flags,
                        const char* objdir,
                        char* link_objs, size_t link_sz) {
    char amal_dir[1200], amal_c[1300], amal_h[1300], lock[1200], veneer[1200], str_h[1200];
    snprintf(amal_dir, sizeof(amal_dir), "%s/contrib/sqlite/amalgamation", base);
    snprintf(amal_c, sizeof(amal_c), "%s/sqlite3.c", amal_dir);
    snprintf(amal_h, sizeof(amal_h), "%s/sqlite3.h", amal_dir);
    snprintf(lock, sizeof(lock), "%s/contrib/sqlite/amalgamation.lock", base);
    snprintf(veneer, sizeof(veneer), "%s/contrib/sqlite/aether_sqlite.c", base);
    snprintf(str_h, sizeof(str_h), "%s/std/string/aether_string.h", base);
    if (!path_exists(amal_c) || !path_exists(amal_h) || !path_exists(veneer)) {
        fprintf(stderr,
            "Error: contrib.sqlite needs SQLite built for %s, and neither source is here.\n"
            "  The pinned amalgamation is not in %s. In a source tree, fetch it with:\n"
            "    scripts/fetch-sqlite-amalgamation.sh\n"
            "  or build libaether_sqlite.a + libsqlite3.a (`make contrib`; for a\n"
            "  cross target, stage them in a CROSSBUILD_SYSROOT, aether-crossbuild).\n",
            tag, amal_dir);
        return false;
    }

    char* sqlite_cflags = cross_lock_cflags(lock, "SQLITE_CFLAGS=");
    if (!sqlite_cflags) return false;   /* out of memory, said */
    char cc_version[256];
    cross_compiler_version(cc_cmd, cc_version, sizeof(cc_version));

    AeSha256 ctx;
    ae_sha256_init(&ctx);
    cross_sha256_update_file(&ctx, amal_c);
    cross_sha256_update_file(&ctx, amal_h);
    cross_sha256_update_str(&ctx, tag);
    cross_sha256_update_str(&ctx, cc_cmd);
    cross_sha256_update_str(&ctx, cc_version);
    cross_sha256_update_str(&ctx, flags);
    cross_sha256_update_str(&ctx, sqlite_cflags);
    unsigned char digest[32];
    ae_sha256_final(&ctx, digest);
    char key[17];
    for (int i = 0; i < 8; i++) snprintf(key + i * 2, 3, "%02x", digest[i]);

    init_cache_dir();
    char* cmd = NULL;
    char* prefix = NULL;
    size_t cmd_cap = 0, prefix_cap = 0;
    bool ok = false;
    char amal_obj[1600], veneer_obj[1600];
    do {
        char slot[1400];
        snprintf(slot, sizeof(slot), "%s/sqlite3-%s-%s.o", s_cache_dir, tag, key);
        if (!path_exists(slot))
            fprintf(stderr, "Compiling SQLite for %s (cached for later builds)...\n", tag);
        if (!cross_cmd_fmt(&prefix, &prefix_cap, "%s %s -w %s -I\"%s\"",
                           cc_cmd, flags, sqlite_cflags, amal_dir)) {
            fprintf(stderr, "Error: out of memory building the SQLite compile command.\n");
            break;
        }
        if (!vendored_cached_obj("sqlite3", tag, key, prefix, amal_c, &cmd, &cmd_cap,
                                 amal_obj, sizeof(amal_obj))) {
            fprintf(stderr, "Error: compiling the SQLite amalgamation for %s failed.\n", tag);
            break;
        }

        /* AETHER_SQLITE_VENDORED: the veneer is compiled against the pinned
         * amalgamation, which has the whole API (aether_sqlite.c). */
        if (!cross_cmd_fmt(&prefix, &prefix_cap, "%s %s -DAETHER_SQLITE_VENDORED=1 -I\"%s\" %s",
                           cc_cmd, flags, amal_dir, tc_include_flags())) {
            fprintf(stderr, "Error: out of memory building the contrib.sqlite compile command.\n");
            break;
        }
        bool vok;
        if (objdir) {
            snprintf(veneer_obj, sizeof(veneer_obj), "%s/aether_sqlite.o", objdir);
            vok = cross_cmd_fmt(&cmd, &cmd_cap, "%s -c \"%s\" -o \"%s\"", prefix, veneer, veneer_obj)
                  && run_cmd_show_warnings(cmd) == 0;
        } else {
            ae_sha256_init(&ctx);
            cross_sha256_update_str(&ctx, key);
            cross_sha256_update_file(&ctx, veneer);
            cross_sha256_update_file(&ctx, str_h);
            cross_sha256_update_str(&ctx, prefix);
            ae_sha256_final(&ctx, digest);
            char vkey[17];
            for (int i = 0; i < 8; i++) snprintf(vkey + i * 2, 3, "%02x", digest[i]);
            vok = vendored_cached_obj("aether_sqlite", tag, vkey, prefix, veneer, &cmd, &cmd_cap,
                                      veneer_obj, sizeof(veneer_obj));
        }
        if (!vok) {
            fprintf(stderr, "Error: compiling contrib.sqlite for %s failed.\n", tag);
            break;
        }
        size_t used = strlen(link_objs);
        int w = snprintf(link_objs + used, link_sz - used, " \"%s\" \"%s\"", veneer_obj, amal_obj);
        if (w < 0 || (size_t)w >= link_sz - used) {
            fprintf(stderr, "Error: the link line has no room for contrib.sqlite.\n");
            break;
        }
        ok = true;
    } while (0);
    free(cmd);
    free(prefix);
    free(sqlite_cflags);
    return ok;
}

/* ---- contrib.xmp from the pinned libxmp source -----------------------------
 *
 * The same arrangement for libxmp: a program importing contrib.xmp asks for
 * `-laether_xmp -lxmp`, and when no archive covers the target the veneer and
 * the libxmp release scripts/fetch-libxmp.sh put in contrib/xmp/libxmp/ are
 * compiled here. libxmp is not one TU but the list libxmp's Makefile.vc
 * builds the full library from (sources.txt), so each source is compiled to
 * its own cache slot, `libxmpNNN-<tag>-<key>.o`, keyed on that source and on
 * what keys the whole set: the release checksum and source list, the
 * compiler command and version, the flags and the lock's LIBXMP_CFLAGS. The
 * headers come from the same checksummed release as the sources.
 *
 * What is appended to `link_objs` is the veneer and one archive of those
 * objects: in `objdir` when there is one (a cross build), else in the cache
 * under the set's key. `obj_list`, when given, gets the objects themselves,
 * for an --emit=staticlib archive (an archive inside an archive is not
 * searched by a linker). */
static void cross_hex_key(AeSha256* ctx, char key[17]) {
    unsigned char digest[32];
    ae_sha256_final(ctx, digest);
    for (int i = 0; i < 8; i++) snprintf(key + i * 2, 3, "%02x", digest[i]);
}

/* Run `ar rcs "<archive>"` over `objs` (quoted paths, space-separated) in
 * batches, so no single command line grows past what a Windows shell runs. */
static bool cross_archive_batched(const char* ar_cmd, const char* archive,
                                  char** objs, int nobjs,
                                  char** cmd, size_t* cmd_cap) {
    remove(archive);
    for (int i = 0; i < nobjs; ) {
        if (!cross_cmd_fmt(cmd, cmd_cap, "%s rcs \"%s\"", ar_cmd, archive)) return false;
        for (int j = 0; j < 24 && i < nobjs; j++, i++) {
            size_t used = strlen(*cmd);
            if (!cross_buf_reserve(cmd, cmd_cap, used + strlen(objs[i]) + 4)) return false;
            snprintf(*cmd + used, *cmd_cap - used, " \"%s\"", objs[i]);
        }
        if (run_cmd_show_warnings(*cmd) != 0) return false;
    }
    return true;
}

bool ae_vendored_xmp(const char* base, const char* tag,
                     const char* cc_cmd, const char* ar_cmd, const char* flags,
                     const char* objdir,
                     char* link_objs, size_t link_sz,
                     char** obj_list, size_t* obj_cap) {
    char dir[1200], list[1300], rec[1300], lock[1200], veneer[1200], str_h[1200], inc[1300];
    snprintf(dir, sizeof(dir), "%s/contrib/xmp/libxmp", base);
    snprintf(list, sizeof(list), "%s/sources.txt", dir);
    snprintf(rec, sizeof(rec), "%s/.sha256", dir);
    snprintf(inc, sizeof(inc), "%s/include", dir);
    snprintf(lock, sizeof(lock), "%s/contrib/xmp/libxmp.lock", base);
    snprintf(veneer, sizeof(veneer), "%s/contrib/xmp/aether_xmp.c", base);
    snprintf(str_h, sizeof(str_h), "%s/std/string/aether_string.h", base);
    if (!path_exists(list) || !path_exists(veneer)) {
        fprintf(stderr,
            "Error: contrib.xmp needs libxmp built for %s, and neither source is here.\n"
            "  The pinned libxmp source is not in %s. In a source tree, fetch it with:\n"
            "    scripts/fetch-libxmp.sh\n"
            "  or build libaether_xmp.a + libxmp.a (`make contrib`; for a cross\n"
            "  target, stage them in a CROSSBUILD_SYSROOT, aether-crossbuild).\n",
            tag, dir);
        return false;
    }

    /* The source list, one path per line, relative to `dir`. */
    char* srcs[512];
    int nsrc = 0;
    {
        FILE* f = fopen(list, "r");
        if (!f) { fprintf(stderr, "Error: cannot read %s\n", list); return false; }
        char* line = NULL;
        size_t cap = 0;
        int got;
        while ((got = ae_read_line(f, &line, &cap)) > 0) {
            size_t n = strlen(line);
            while (n && (line[n-1] == '\n' || line[n-1] == '\r' || line[n-1] == ' ')) line[--n] = '\0';
            if (!n) continue;
            if (nsrc == (int)(sizeof(srcs) / sizeof(srcs[0]))) { got = -2; break; }
            if (!(srcs[nsrc] = strdup(line))) { got = -1; break; }
            nsrc++;
        }
        free(line);
        fclose(f);
        if (got < 0 || nsrc == 0) {
            for (int i = 0; i < nsrc; i++) free(srcs[i]);
            fprintf(stderr, "Error: %s is %s.\n", list,
                    got == -2 ? "longer than this toolchain expects" :
                    nsrc == 0 ? "empty" : "unreadable (out of memory)");
            return false;
        }
    }

    char* xmp_cflags = cross_lock_cflags(lock, "LIBXMP_CFLAGS=");
    char cc_version[256];
    cross_compiler_version(cc_cmd, cc_version, sizeof(cc_version));

    AeSha256 ctx;
    char key[17];
    ae_sha256_init(&ctx);
    cross_sha256_update_file(&ctx, rec);
    cross_sha256_update_file(&ctx, list);
    cross_sha256_update_str(&ctx, tag);
    cross_sha256_update_str(&ctx, cc_cmd);
    cross_sha256_update_str(&ctx, cc_version);
    cross_sha256_update_str(&ctx, flags);
    cross_sha256_update_str(&ctx, xmp_cflags ? xmp_cflags : "");
    cross_hex_key(&ctx, key);

    init_cache_dir();
    char* cmd = NULL;
    char* prefix = NULL;
    size_t cmd_cap = 0, prefix_cap = 0;
    char* objs[512] = { 0 };
    bool ok = false;
    char archive[1600], veneer_obj[1600];
    do {
        if (!xmp_cflags) break;   /* out of memory, said */
        /* The archive of the whole set, when the cache has it, is all a
         * native build needs. */
        bool have_archive = false;
        if (objdir) {
            snprintf(archive, sizeof(archive), "%s/libxmp.a", objdir);
        } else {
            snprintf(archive, sizeof(archive), "%s/libxmp-%s-%s.a", s_cache_dir, tag, key);
            if (path_exists(archive)) { cache_touch(archive); have_archive = true; }
        }
        bool need_objs = !have_archive || obj_list;
        if (need_objs) {
            if (!cross_cmd_fmt(&prefix, &prefix_cap, "%s %s -w %s -I\"%s\"",
                               cc_cmd, flags, xmp_cflags, inc)) {
                fprintf(stderr, "Error: out of memory building the libxmp compile command.\n");
                break;
            }
            bool said = false, failed = false;
            for (int i = 0; i < nsrc; i++) {
                char src[1600], stem[32], okey[17];
                snprintf(src, sizeof(src), "%s/%s", dir, srcs[i]);
                snprintf(stem, sizeof(stem), "libxmp%03d", i);
                ae_sha256_init(&ctx);
                cross_sha256_update_str(&ctx, key);
                cross_sha256_update_str(&ctx, srcs[i]);
                cross_sha256_update_file(&ctx, src);
                cross_hex_key(&ctx, okey);
                char slot[1400];
                snprintf(slot, sizeof(slot), "%s/%s-%s-%s.o", s_cache_dir, stem, tag, okey);
                if (!said && !path_exists(slot)) {
                    fprintf(stderr, "Compiling libxmp for %s (%d sources, cached for later builds)...\n",
                            tag, nsrc);
                    said = true;
                }
                char obj[1600];
                if (!vendored_cached_obj(stem, tag, okey, prefix, src, &cmd, &cmd_cap,
                                         obj, sizeof(obj)) ||
                    !(objs[i] = strdup(obj))) {
                    fprintf(stderr, "Error: compiling libxmp's %s for %s failed.\n", srcs[i], tag);
                    failed = true;
                    break;
                }
            }
            if (failed) break;
        }
        if (!have_archive) {
            char tmp[1700];
            if (objdir) snprintf(tmp, sizeof(tmp), "%s", archive);
            else snprintf(tmp, sizeof(tmp), "%s.tmp.%d", archive, (int)getpid());
            if (!cross_archive_batched(ar_cmd, tmp, objs, nsrc, &cmd, &cmd_cap)) {
                fprintf(stderr, "Error: archiving libxmp for %s failed.\n", tag);
                remove(tmp);
                break;
            }
            if (!objdir) {
                if (cache_publish(tmp, archive) == 0) cache_enforce_limit(archive, 0);
                else snprintf(archive, sizeof(archive), "%s", tmp);
            }
        }

        /* The veneer, against the pinned headers. */
        if (!cross_cmd_fmt(&prefix, &prefix_cap, "%s %s %s -I\"%s\" %s",
                           cc_cmd, flags, xmp_cflags, inc, tc_include_flags())) {
            fprintf(stderr, "Error: out of memory building the contrib.xmp compile command.\n");
            break;
        }
        bool vok;
        if (objdir) {
            snprintf(veneer_obj, sizeof(veneer_obj), "%s/aether_xmp.o", objdir);
            vok = cross_cmd_fmt(&cmd, &cmd_cap, "%s -c \"%s\" -o \"%s\"", prefix, veneer, veneer_obj)
                  && run_cmd_show_warnings(cmd) == 0;
        } else {
            char vkey[17];
            ae_sha256_init(&ctx);
            cross_sha256_update_str(&ctx, key);
            cross_sha256_update_file(&ctx, veneer);
            cross_sha256_update_file(&ctx, str_h);
            cross_sha256_update_str(&ctx, prefix);
            cross_hex_key(&ctx, vkey);
            vok = vendored_cached_obj("aether_xmp", tag, vkey, prefix, veneer, &cmd, &cmd_cap,
                                      veneer_obj, sizeof(veneer_obj));
        }
        if (!vok) {
            fprintf(stderr, "Error: compiling contrib.xmp for %s failed.\n", tag);
            break;
        }
        size_t used = strlen(link_objs);
        int w = snprintf(link_objs + used, link_sz - used, " \"%s\" \"%s\"", veneer_obj, archive);
        if (w < 0 || (size_t)w >= link_sz - used) {
            fprintf(stderr, "Error: the link line has no room for contrib.xmp.\n");
            break;
        }
        if (obj_list) {
            bool grown = true;
            size_t pos = *obj_list ? strlen(*obj_list) : 0;
            for (int i = 0; i < nsrc && grown; i++) {
                grown = cross_buf_reserve(obj_list, obj_cap, pos + strlen(objs[i]) + 4);
                if (grown) pos += (size_t)snprintf(*obj_list + pos, *obj_cap - pos, " \"%s\"", objs[i]);
            }
            if (grown) {
                grown = cross_buf_reserve(obj_list, obj_cap, pos + strlen(veneer_obj) + 4);
                if (grown) snprintf(*obj_list + pos, *obj_cap - pos, " \"%s\"", veneer_obj);
            }
            if (!grown) {
                fprintf(stderr, "Error: out of memory listing contrib.xmp's objects.\n");
                break;
            }
        }
        ok = true;
    } while (0);
    for (int i = 0; i < nsrc; i++) { free(srcs[i]); free(objs[i]); }
    free(cmd);
    free(prefix);
    free(xmp_cflags);
    return ok;
}

int run_cross_build(const char* c_file, const char* out_file,
                           bool optimize, const char* extra,
                           const char* ztriple, bool emit_lib,
                           bool emit_staticlib) {
    char manifest[2048], base[1024];
    if (!cross_find_manifest(manifest, sizeof(manifest), base, sizeof(base))) {
        fprintf(stderr,
            "Error: cross-compilation needs the runtime source MANIFEST, which was "
            "not found (looked under %s/build and %s/share/aether). Run `make stdlib` "
            "in a source tree, or reinstall the toolchain.\n", tc.root, tc.root);
        return 1;
    }
    static char srcs[256][CROSS_SRC_PATH_MAX];
    int n = cross_collect_core_list(srcs, 256, manifest, base);
    if (n <= 0) {
        fprintf(stderr, "Error: could not assemble the cross-compile source set from %s.\n",
                manifest);
        return 1;
    }
    /* wasi links the cooperative scheduler instead of the multicore one — see
     * cross_use_coop_scheduler for why a link error cannot be relied on here. */
    if (cross_target_is_wasi(ztriple)) {
        n = cross_use_coop_scheduler(srcs, n, base);
        if (n < 0) return 1;
    }

    bool is_apple = cross_target_is_apple(ztriple);
    char cc_cmd[3072];
    char ar_cmd[1024];
    if (!cross_toolchain(ztriple, cc_cmd, sizeof(cc_cmd), ar_cmd, sizeof(ar_cmd))) return 1;

    /* Fresh per-build object directory, in ae's private temp directory
     * (#3745): the objects are linked into the artifact, so no one else may
     * be able to make the directory first or change what is in it. */
    char objdir[1024];
    if (!ae_private_temp_path(objdir, sizeof(objdir), "cross")) return 1;
    mkdirs(objdir);

    const char* user_cflags = get_cflags();
    /* `zig cc` emits DWARF by DEFAULT, even at -O2, and nothing here used to
     * pass -g0 -- so a cross artifact was overwhelmingly debug information
     * (measured: 97.4% of a two-function wasi library). --size asks for the
     * smallest artifact, so it takes -Oz and suppresses that debug info. */
    /* -Oz is safe here where it is not on the native path: zig bundles its
     * own clang, so the version is not the host compiler's to vary. */
    /* AETHER_WRAP_CFLAGS on all three: a cross build has to compute what the
     * native build computes, and `int` wrapping is part of the language rather
     * than of the host (#1957). AETHER_CLANG_DEPTH_CFLAGS too: zig cc and
     * xcrun clang are Clang, which refuses C nested past 256 brackets
     * unless told otherwise (#3574). */
    const char* base_opt = ae_build_size_mode() ? "-Oz -g0" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS
                         : (optimize ? "-O2" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS
                                     : "-O0 -g" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS);
    char opt[256];
    cross_opt_flags(opt, sizeof(opt), base_opt, cc_cmd, optimize);
    /* For --emit=lib / --emit=staticlib the runtime+stdlib objects that go into
     * libaether.a are linked into a SHARED object, so every one must be built
     * -fPIC — `-shared -fPIC` on the final link cannot retroactively fix an
     * object compiled with absolute (R_X86_64_32/32S/PC32) relocations, and
     * ld.lld rejects such an object in a .so. -fPIC also switches the default
     * x86_64 TLS model from initial-exec (R_X86_64_TPOFF32, illegal in a .so)
     * to a dynamic model the AETHER_TLS_SHARED annotation already asks for, so
     * it clears the `tls_depth` TLS relocation too. Applied to every ELF/PE
     * target: linux/macos happen to default to PIC on their zig targets and so
     * never hit this, but FreeBSD 15's target does not, so its --emit=lib link
     * failed with a wall of "recompile with -fPIC" until the OBJECTS got it
     * (the final-link -fPIC from the earlier fix was necessary but not
     * sufficient). Harmless where PIC is already the default. Apple/wasm have
     * their own object models and don't need the flag added here. (selaenium
     * FreeBSD release leg on ae 0.679.0; asks/aether-freebsd-crossbuild-*.) */
    const char* lib_pic =
        (emit_lib || emit_staticlib) && !is_apple && !strstr(ztriple, "wasm")
            ? " -fPIC" : "";
    /* The --extra / extra_sources files, then the C files the modules of the
     * closure ship (`@source`, #2125) — the native path's build_gcc_cmd does
     * the same; without it a cross build of a program importing such a module
     * fails at the link with the module's own symbols undefined. */
    const char* ae_sources = get_aether_source_files(c_file);
    /* -I for each module that declared a `@c_include` (#1986): the generated
     * C includes the header by the name the module wrote, and these say
     * where that name resolves. The cross path compiles the same file. */
    const char* ae_includes = get_aether_include_flags(c_file);
    if (!ae_sources || !ae_includes) return 1;   /* out of memory, said */
    const char* ex = merge_source_lists(extra, ae_sources);
    if (!ex) return 1;   /* out of memory, said */
    char* scoped_ex = NULL;   /* ex with module sources as objects; freed on return */
    /* std.audio's vendored miniaudio auto-selects a backend by platform macro:
     * on a macos target it #includes <CoreAudio/CoreAudio.h>, an APPLE FRAMEWORK
     * header that zig's bundled macOS SDK stubs deliberately do NOT ship (the
     * Apple-licensed part). A cross-built binary can't use CoreAudio without a
     * real Mac SDK anyway, so disable it: -DMA_NO_COREAUDIO makes miniaudio fall
     * back to its null backend (std.audio reports unavailable at runtime — same
     * warn-and-degrade as openssl/nghttp2 on a Tier-B target). Without this, a
     * macos cross-build of ANY program fails compiling aether_audio.c, even one
     * that never touches std.audio (the runtime always compiles it). */
    /* feature_defs grows below when the CROSSBUILD_SYSROOT probe finds a
     * Tier-2 lib staged: each such lib both LINKS (crossbuild_libs) and
     * COMPILES REAL (its -DAETHER_HAS_* here). Sized for the base defs plus
     * every Tier-2 macro. */
    char feature_defs[2048] = AETHER_REQUIRED_DEFINES;
    /* iOS needs the same treatment for a different reason: miniaudio's Apple
     * backend is CoreAudio on macOS but AVAudioSession (Objective-C) on iOS,
     * so aether_audio.c stops being valid C there and fails the compile for
     * every program, audio or not. MA_NO_COREAUDIO selects the null backend on
     * both, so std.audio reports unavailable at runtime instead. */
    if (cross_target_is_apple(ztriple)) {
        strncat(feature_defs, " -DMA_NO_COREAUDIO",
                sizeof(feature_defs) - strlen(feature_defs) - 1);
    }
    if (cross_target_is_wasi(ztriple)) {
        strncat(feature_defs, " " AETHER_WASI_DEFINES " " AETHER_WASI_EXE_DEFINES,
                sizeof(feature_defs) - strlen(feature_defs) - 1);
    }
    /* Tier-B (FreeBSD) targets need a base sysroot for headers and libraries;
     * AETHER_SYSROOT points at it (bases/<cpu>-freebsd[ver]/ from
     * aether-crossbuild). Applied to BOTH compile and link. Empty for the
     * self-contained Tier-A targets. NB: for a FreeBSD target, `--sysroot`
     * ALONE does not make zig cc search the sysroot's usr/include and
     * usr/lib (unlike its bundled targets) — the -I/-L must be explicit
     * (verified with the repository-pinned Zig). */
    char sysroot_flag[3200];   /* COMPILE flags: --sysroot + -I/-L */
    char fbsd_link[4096];      /* LINK tail: FreeBSD threading library */
    char fbsd_platform_libs[2048]; /* LINK tail: FreeBSD platform -l names */
    char win_platform_libs[512];   /* LINK tail: Windows system -l names */
    sysroot_flag[0] = '\0';
    fbsd_link[0] = '\0';
    fbsd_platform_libs[0] = '\0';
    win_platform_libs[0] = '\0';
    /* Windows system libs. std.cryptography's OS RNG uses BCryptGenRandom
     * (bcrypt.dll); winsock, crypt32, advapi32 etc. are pulled by the runtime
     * and static openssl. Same shape as fbsd_platform_libs (casper) — a
     * target-specific always-on set the cross link must append (zig bundles the
     * mingw CRT but NOT these -l names). Matches the native Windows
     * win_link_libs. Detected off the zig triple (…-windows-gnu). */
    if (strstr(ztriple, "windows")) {
        snprintf(win_platform_libs, sizeof(win_platform_libs),
                 "-lws2_32 -lcrypt32 -lgdi32 -luser32 -ladvapi32 -lbcrypt -ldbghelp");
    }
    if (cross_target_needs_sysroot(ztriple) && strstr(ztriple, "android")) {
        /* Android: bionic from the sysroot via a zig libc file. The link
         * takes the same ELF sysroot path FreeBSD does (fbsd_link non-empty);
         * bionic has threads in libc, so the tail is only libdl (std.audio's
         * dlopen) ahead of the -lm that path always adds. */
        const char* sr = getenv("AETHER_SYSROOT");
        if (!sr || !*sr) {
            fprintf(stderr,
                "Error: target %s needs an Android sysroot, but AETHER_SYSROOT is unset.\n"
                "  Fetch it with aether-crossbuild:\n"
                "    ./scripts/fetch-android-sysroot.sh aarch64 29\n"
                "  then: AETHER_SYSROOT=<crossbuild>/bases/aarch64-android29 ae build ... --target=aarch64-linux-android\n",
                ztriple);
            return 1;
        }
        if (!cross_android_setup(ztriple, sr, sysroot_flag, sizeof(sysroot_flag))) return 1;
        snprintf(fbsd_link, sizeof(fbsd_link), "-ldl");
    } else if (cross_target_needs_sysroot(ztriple)) {
        const char* sr = getenv("AETHER_SYSROOT");
        if (!sr || !*sr) {
            fprintf(stderr,
                "Error: target %s needs a FreeBSD base sysroot, but AETHER_SYSROOT is unset.\n"
                "  Provision the FreeBSD system headers and libraries with aether-crossbuild:\n"
                "    ./scripts/fetch-freebsd-base.sh <cpu> [major]   # e.g. x86_64 15\n"
                "  then: AETHER_SYSROOT=<crossbuild>/bases/<cpu>-freebsd[ver] ae build ... --target=%s\n",
                ztriple, ztriple);
            return 1;
        }
        /* AETHER_SYSROOT being SET is not the same as it being usable. A
         * deps-only sysroot (aether-crossbuild provisions one from
         * deps.lock, holding libssl/libz/libpcre2 and no base system) gets
         * past the check above and then fails deep in the link with
         * `unable to find dynamic system library 'cap_dns'` — a message that
         * says nothing about the base being absent, and sends people looking
         * at the library search path instead. Probing for libc here turns
         * that into the one instruction that fixes it.
         *
         * Both layouts are accepted: a real FreeBSD tree keeps libc at
         * usr/lib, and a flat staging dir at lib. Only the absence of BOTH
         * means the base was never fetched. */
        {
            char probe[1024];
            struct stat st;
            int have_base = 0;
            snprintf(probe, sizeof(probe), "%s/usr/lib/libc.a", sr);
            if (stat(probe, &st) == 0) have_base = 1;
            if (!have_base) {
                snprintf(probe, sizeof(probe), "%s/lib/libc.a", sr);
                if (stat(probe, &st) == 0) have_base = 1;
            }
            if (!have_base) {
                fprintf(stderr,
                    "Error: AETHER_SYSROOT=%s has no FreeBSD base (no libc.a in\n"
                    "  either usr/lib or lib), so the link would fail on base symbols\n"
                    "  such as cap_dns that libaether.a always references.\n"
                    "  A deps-only sysroot is not enough; fetch the base as well:\n"
                    "    ./scripts/fetch-freebsd-base.sh <cpu> [major]   # e.g. x86_64 15\n"
                    "  then point AETHER_SYSROOT at <crossbuild>/bases/<cpu>-freebsd[ver].\n",
                    sr);
                return 1;
            }
        }
        /* Zig 0.16 resolves target-root -L paths beneath --sysroot. Supplying
         * already-prefixed host paths makes it prefix the sysroot twice. Zig
         * now supplies the CRT/libc itself; adding the base startup objects
         * duplicates `_start`. libthr remains an explicit platform dependency
         * of the scheduler and actor runtime. */
        snprintf(sysroot_flag, sizeof(sysroot_flag),
                 "--sysroot=%s -I%s/usr/include -L/usr/lib -L/lib", sr, sr);
        snprintf(fbsd_link, sizeof(fbsd_link), "-lthr");

        /* Platform libs the FreeBSD link needs, mirroring the NATIVE FreeBSD
         * build (ae.c ~2368). The base sysroot's -L (from sysroot_flag) already
         * resolves these; only the -l names were missing on the cross path.
         *
         * casper — ALWAYS: std/casper/aether_casper.c is unconditionally in
         * libaether.a and calls cap_getpwnam / cap_sysctlbyname / cap_getaddrinfo
         * / ..., so a FreeBSD cross-link fails with `undefined symbol: cap_*`
         * regardless of what the app imports. The base ships all of them. The
         * complete set, per the cap_* symbols aether_casper.c references:
         *   cap_init/cap_close/cap_service_open -> libcasper (core)
         *   cap_getpwnam                        -> libcap_pwd
         *   cap_sysctl(byname)                  -> libcap_sysctl
         *   (grp)                               -> libcap_grp
         *   cap_getaddrinfo (aether_casper_resolve, DNS) -> libcap_dns
         * cap_dns was the one #1216 missed (its DNS path only surfaces after
         * pwd/sysctl resolve). We emit the names literally rather than via
         * AETHER_CASPER_LIBS — that macro is populated by globbing the HOST's
         * /lib when `ae` is built on FreeBSD, and is empty in an `ae`
         * cross-compiled/built on Linux.
         *
         * casper is FreeBSD-only. The openssl/nghttp2/zlib/pcre2 (Tier-2) libs
         * are target-AGNOSTIC and handled by crossbuild_libs below, so they
         * work for windows/linux/macos too — not just freebsd. */
        snprintf(fbsd_platform_libs, sizeof(fbsd_platform_libs),
                 "-lcasper -lcap_pwd -lcap_sysctl -lcap_grp -lcap_dns");
    }

    /* Tier-2 libs from a CROSSBUILD_SYSROOT — CONDITIONAL and TARGET-AGNOSTIC.
     * openssl/nghttp2/zlib/pcre2 are not bundled by zig for any target;
     * aether-crossbuild's provision.sh <triple> builds them into
     * sysroots/<triple>/. When that sysroot is provided (same CROSSBUILD_SYSROOT
     * contract #1213 gave contrib_build.sh), append its -L + the -l names so
     * std.cryptography / std.http / std.zlib / std.regex link for real — for
     * FreeBSD AND Windows AND linux/macos. Without it, warn-and-omit stands
     * (the features report unavailable at runtime). The -l names are the same
     * across targets; only the -L (the sysroot) differs. */
    char crossbuild_libs[4096];
    crossbuild_libs[0] = '\0';
    {
        const char* xsr = getenv("CROSSBUILD_SYSROOT");
        if (xsr && *xsr) {
            /* Link a tier-2 lib ONLY when BOTH (a) it is staged in the sysroot
             * AND (b) the program's resolved import closure actually requests
             * it (the `// aether-link:` header codegen emitted). Gating on (a)
             * alone over-links every staged archive — a sysroot provisioned
             * with `CB_LIBS="zlib pcre2 openssl"` plus the contrib veneers
             * stages libpcre2-8.a / libaether_sqlite.a / ... even for a
             * program that imports none of them. zig 0.13 tolerated the
             * dangling `-l`s; zig 0.16 hard-errors ("unable to find dynamic
             * system library 'pcre2-8'"), so (b) is required. openssl is the
             * pair libssl.a + libcrypto.a; the rest are 1:1.
             *
             * Libs are linked BY ABSOLUTE PATH (`$xsr/lib/libNAME.a`), not
             * `-L$xsr/lib -lNAME`: zig 0.16 resolves a bare `-L` path beneath
             * `--sysroot`, so an absolute `-L=/abs/sysroots/...` becomes
             * `<base-sysroot>/abs/sysroots/...` and the libs are never found
             * (the FileNotFound the tier-2 -L produced under 0.16). An absolute
             * archive path on the link line is a plain input file, immune to
             * that rewriting. */
            char* link_hdr = NULL;
            if (cross_read_aether_link_raw(c_file, &link_hdr) < 0) return 1;
            size_t p = 0;
            crossbuild_libs[0] = '\0';
            /* The sysroot's headers (openssl/, zlib.h, pcre2.h, ...) must be on
             * the COMPILE include path too, else enabling a real path below
             * (-DAETHER_HAS_OPENSSL etc.) hits `openssl/ssl.h file not found`.
             * Added once, unconditionally when a CROSSBUILD_SYSROOT is set —
             * harmless when a probed lib is absent (nothing includes its
             * header) and required when present. */
            strncat(feature_defs, " -I",
                    sizeof(feature_defs) - strlen(feature_defs) - 1);
            strncat(feature_defs, xsr,
                    sizeof(feature_defs) - strlen(feature_defs) - 1);
            strncat(feature_defs, "/include",
                    sizeof(feature_defs) - strlen(feature_defs) - 1);
            char probe[2600];
            /* `defines` is the -D that makes the corresponding stdlib source
             * compile its REAL path instead of the "unavailable" stub. It MUST
             * accompany the -l: linking libcrypto.a without -DAETHER_HAS_OPENSSL
             * leaves the stub compiled in (the -l references nothing) — which
             * is exactly the bug where a cross-built agent's hmac_sha256_hex
             * returned "" despite a staged sysroot. Empty for libs with no
             * compile-time guard (contrib veneers link but have no AETHER_HAS_*
             * macro of their own). */
            /* `probe`   — the archive whose presence gates the whole entry.
             * `names`   — the `-l` names, used ONLY to test the aether-link
             *             header (does the program request this lib?).
             * `archives`— the lib basenames to link BY ABSOLUTE PATH, in link
             *             order (veneer before its backing lib).
             * `defines` — the -D enabling the stdlib source's real path. */
            struct { const char* probe; const char* names;
                     const char* archives; const char* defines; } t2[] = {
                /* openssl: libssl.a + libcrypto.a. std.cryptography's HMAC/SHA
                 * need only libcrypto, but the source guard is a single
                 * AETHER_HAS_OPENSSL and TLS (std.http) needs libssl too, so
                 * both are linked together whenever either -l is requested. */
                { "ssl",     "-lssl -lcrypto", "ssl crypto", "-DAETHER_HAS_OPENSSL" },
                { "nghttp2", "-lnghttp2",      "nghttp2",    "-DAETHER_HAS_NGHTTP2" },
                { "z",       "-lz",            "z",          "-DAETHER_HAS_ZLIB" },
                { "pcre2-8", "-lpcre2-8",      "pcre2-8",    "-DAETHER_HAS_PCRE2" },
                /* contrib.sqlite: the Aether veneer archive
                 * (libaether_sqlite.a) BEFORE the underlying C lib
                 * (libsqlite3.a) — ld.lld's single pass needs the veneer's
                 * sqlite3_* references resolved by the lib that follows. */
                { "aether_sqlite", "-laether_sqlite -lsqlite3",
                  "aether_sqlite sqlite3", "" },
                /* contrib.xmp: the veneer, then libxmp. */
                { "aether_xmp", "-laether_xmp -lxmp",
                  "aether_xmp xmp", "" },
            };
            for (size_t i = 0; i < sizeof(t2) / sizeof(t2[0]); i++) {
                snprintf(probe, sizeof(probe), "%s/lib/lib%s.a", xsr, t2[i].probe);
                /* Gate: staged AND requested by the program's import closure. */
                if (!path_exists(probe)) continue;
                if (!cross_link_wants(link_hdr, t2[i].names)) continue;
                if (p < sizeof(crossbuild_libs)) {
                    /* Link each archive by absolute path (immune to zig 0.16's
                     * --sysroot -L rewriting), in the table's link order. */
                    char abuf[256];
                    snprintf(abuf, sizeof(abuf), "%s", t2[i].archives);
                    for (char* a = strtok(abuf, " "); a; a = strtok(NULL, " ")) {
                        p += (size_t)snprintf(crossbuild_libs + p,
                                              sizeof(crossbuild_libs) - p,
                                              " \"%s/lib/lib%s.a\"", xsr, a);
                    }
                    /* Also compile the matching stdlib source's REAL path, not
                     * its stub — the fix for the "linked but stubbed" bug. */
                    if (t2[i].defines[0]) {
                        strncat(feature_defs, " ",
                                sizeof(feature_defs) - strlen(feature_defs) - 1);
                        strncat(feature_defs, t2[i].defines,
                                sizeof(feature_defs) - strlen(feature_defs) - 1);
                    }
                }
            }
            free(link_hdr);
        }
    }
    /* contrib.sqlite with no staged archives: compile it from the pinned
     * amalgamation (#1372, see ae_vendored_sqlite). A sysroot that staged
     * libaether_sqlite.a keeps precedence, as pcre2's does below. */
    bool vendored_sqlite = false;
    if (!strstr(crossbuild_libs, "libaether_sqlite.a")) {
        char* link_hdr = NULL;
        if (cross_read_aether_link_raw(c_file, &link_hdr) < 0) return 1;
        vendored_sqlite = cross_link_wants(link_hdr, "-laether_sqlite") != 0;
        free(link_hdr);
    }
    /* contrib.xmp likewise, from the pinned libxmp source (ae_vendored_xmp). */
    bool vendored_xmp = false;
    if (!strstr(crossbuild_libs, "libaether_xmp.a")) {
        char* link_hdr = NULL;
        if (cross_read_aether_link_raw(c_file, &link_hdr) < 0) return 1;
        vendored_xmp = cross_link_wants(link_hdr, "-laether_xmp") != 0;
        free(link_hdr);
    }
    /* std.regex needs no sysroot (#1389): when nothing above staged a real
     * libpcre2-8 (no CROSSBUILD_SYSROOT, or one without pcre2), compile the
     * vendored engine instead. AETHER_VENDOR_PCRE2 turns
     * std/regex/aether_pcre2_vendored.c — already in the MANIFEST compile
     * loop below — from an empty TU into the full unity build, and switches
     * aether_regex.c to the in-tree pcre2.h; both are self-contained
     * (relative includes), so no -I and no -l is needed for any target.
     * A sysroot-staged pcre2 keeps precedence: its define is already in
     * feature_defs and its -lpcre2-8 in crossbuild_libs, and adding the
     * vendored engine on top would compile two copies of the same symbols. */
    if (!strstr(feature_defs, "-DAETHER_HAS_PCRE2")) {
        strncat(feature_defs, " -DAETHER_HAS_PCRE2 -DAETHER_VENDOR_PCRE2",
                sizeof(feature_defs) - strlen(feature_defs) - 1);
    }
    /* std.yaml likewise needs no sysroot: AETHER_VENDOR_YAML turns
     * std/yaml/aether_libfyaml_vendored.c (in the MANIFEST compile loop
     * below) into the vendored libfyaml and aether_yaml.c into the real
     * bindings. The library includes <libfyaml.h>, so its include/ goes on
     * the path (as -I, ahead of any other include directory), and
     * libfyaml_compat stands in for the <mach/mach_vm.h> zig's macOS headers
     * lack (as -idirafter, behind any real one). No -l: the library is in
     * the archive. Not for wasi, which has no mmap or threads for it, nor
     * for iOS (device or simulator; Mac Catalyst builds against the macOS
     * SDK and keeps it): libfyaml calls mach_vm_map(), whose header the iOS
     * SDK marks `#error mach_vm.h unsupported`. std.yaml stays the stub on
     * both. */
    bool yaml_ios = strstr(ztriple, "-ios") && !cross_target_is_macabi(ztriple);
    /* The -I goes first on the compile line (yaml_inc), ahead of the
     * sysroot's and CROSSBUILD_SYSROOT's include directories. */
    char yaml_inc[sizeof(base) + 64];
    yaml_inc[0] = '\0';
    if (!cross_target_is_wasi(ztriple) && !yaml_ios) {
        char ydefs[sizeof(base) + 128];
        snprintf(ydefs, sizeof(ydefs),
                 " -DAETHER_HAS_YAML -DAETHER_VENDOR_YAML"
                 " -idirafter \"%s/std/yaml/libfyaml_compat\"", base);
        if (strlen(feature_defs) + strlen(ydefs) >= sizeof(feature_defs)) {
            /* A cut include path would fail the compile obscurely. */
            fprintf(stderr, "Error: the toolchain path is too long for the cross-compile flags: %s\n", base);
            return 1;
        }
        strcat(feature_defs, ydefs);
        snprintf(yaml_inc, sizeof(yaml_inc), " -I\"%s/std/yaml/libfyaml/include\"", base);
    }
    /* Heap-grown rather than fixed: the command line is dominated by
     * tc.include_flags, which is itself heap-grown and scales with the install
     * prefix length and the module count. A fixed buffer turned a longer-than-
     * usual prefix into "cross-compile command exceeded the N-byte buffer",
     * with no way for the user to shorten anything that mattered. */
    char* cmd = NULL;
    size_t cmd_cap = 0;
    /* Accumulated quoted "<objpath>" list, in compile order, for the ar
     * step. run_command tokenizes the command itself (no shell), so the
     * archive must name each object explicitly rather than glob. Also grows:
     * it holds one quoted path per runtime object. */
    char* objlist = NULL;
    size_t objlist_cap = 0;
    size_t obj_pos = 0;
    /* The compiled libraries the program imports, then AETHER_LDFLAGS_EXTRA,
     * last on the link as on the native one. aether.toml's link_flags stay
     * out: they name this machine's libraries. */
    const char* env_link = getenv("AETHER_LDFLAGS_EXTRA");
    char* user_link = cross_strdup_printf("%s %s", ae_import_link_flags(), env_link ? env_link : "");
    /* The name an ELF library gives itself (ae_library_soname). */
    const char* soname = emit_lib ? ae_library_soname(out_file) : NULL;
    char* soname_flag = soname ? cross_strdup_printf(" \"-Wl,-soname,%s\"", soname)
                               : cross_strdup_printf("%s", "");
    if (!user_link || !soname_flag) {
        fprintf(stderr, "Error: out of memory building the cross-compile command.\n");
        return 1;
    }
    if (!cross_buf_reserve(&objlist, &objlist_cap, 1)) {
        fprintf(stderr, "Error: out of memory building the cross-compile command.\n");
        return 1;
    }
    objlist[0] = '\0';
    int rc = 1;

    int w;
    do {
        /* 1. Compile each core source to its own object in objdir. zig cc
         *    -c emits only one object when handed several sources at once,
         *    so compile one at a time (all core basenames are unique). */
        bool compile_failed = false;
        for (int i = 0; i < n; i++) {
            const char* bn = strrchr(srcs[i], '/');
            bn = bn ? bn + 1 : srcs[i];
            char objpath[2048];
            /* basename with its trailing ".c" replaced by ".o" */
            snprintf(objpath, sizeof(objpath), "%s/%.*so", objdir,
                     (int)(strlen(bn) - 1), bn);
            if (!cross_cmd_fmt(&cmd, &cmd_cap,
                "%s%s %s%s %s %s %s %s -c \"%s\" -o \"%s\"",
                cc_cmd, yaml_inc, sysroot_flag, lib_pic, opt, feature_defs, user_cflags, tc_include_flags(),
                srcs[i], objpath)) {
                fprintf(stderr, "Error: out of memory building the cross-compile command.\n");
                compile_failed = true;
                break;
            }
            if (run_cmd_show_warnings(cmd) != 0) {
                fprintf(stderr, "Error: cross-compiling %s for %s failed.\n", srcs[i], ztriple);
                compile_failed = true;
                break;
            }
            size_t need = obj_pos + strlen(objpath) + 4;
            if (!cross_buf_reserve(&objlist, &objlist_cap, need)) {
                fprintf(stderr, "Error: out of memory building the cross-compile object list.\n");
                compile_failed = true;
                break;
            }
            int ow = snprintf(objlist + obj_pos, objlist_cap - obj_pos,
                              "%s\"%s\"", obj_pos ? " " : "", objpath);
            if (ow < 0) { compile_failed = true; break; }
            obj_pos += (size_t)ow;
        }
        if (compile_failed) break;

        /* 2. Archive the objects (named explicitly, no glob) so the final
         *    link pulls only what the program references (native
         *    `-laether` semantics). */
        if (!cross_cmd_fmt(&cmd, &cmd_cap,
            "%s rcs \"%s/libaether.a\" %s", ar_cmd, objdir, objlist)) {
            fprintf(stderr, "Error: out of memory building the cross-compile archive command.\n");
            break;
        }
        if (run_cmd_show_warnings(cmd) != 0) {
            fprintf(stderr, "Error: archiving the cross runtime failed.\n");
            break;
        }

        /* 2a. contrib.sqlite from the pinned amalgamation (#1372). Its two
         *     objects join the link after libaether.a, and the object list
         *     too, so an --emit=staticlib archive carries them as well. */
        if (vendored_sqlite) {
            char sqlite_flags[4096];
            snprintf(sqlite_flags, sizeof(sqlite_flags), "%s%s %s %s",
                     sysroot_flag, lib_pic, opt, user_cflags);
            char sqlite_objs[3000] = "";
            if (!ae_vendored_sqlite(base, ztriple, cc_cmd, sqlite_flags, objdir,
                                       sqlite_objs, sizeof(sqlite_objs)))
                break;
            size_t cl = strlen(crossbuild_libs);
            snprintf(crossbuild_libs + cl, sizeof(crossbuild_libs) - cl, "%s", sqlite_objs);
            if (!cross_buf_reserve(&objlist, &objlist_cap, obj_pos + strlen(sqlite_objs) + 1)) {
                fprintf(stderr, "Error: out of memory building the cross-compile object list.\n");
                break;
            }
            snprintf(objlist + obj_pos, objlist_cap - obj_pos, "%s", sqlite_objs);
            obj_pos += strlen(sqlite_objs);
        }
        /* 2a'. contrib.xmp from the pinned libxmp source: the veneer and
         *      an archive of libxmp join the link; an --emit=staticlib
         *      archive takes libxmp's objects themselves. */
        if (vendored_xmp) {
            char xmp_flags[4096];
            snprintf(xmp_flags, sizeof(xmp_flags), "%s%s %s %s",
                     sysroot_flag, lib_pic, opt, user_cflags);
            char xmp_objs[3400] = "";
            char* xmp_list = NULL;
            size_t xmp_list_cap = 0;
            bool xok = ae_vendored_xmp(base, ztriple, cc_cmd, ar_cmd, xmp_flags, objdir,
                                       xmp_objs, sizeof(xmp_objs),
                                       emit_staticlib ? &xmp_list : NULL,
                                       emit_staticlib ? &xmp_list_cap : NULL);
            if (!xok) { free(xmp_list); break; }
            size_t cl = strlen(crossbuild_libs);
            snprintf(crossbuild_libs + cl, sizeof(crossbuild_libs) - cl, "%s", xmp_objs);
            const char* add = emit_staticlib && xmp_list ? xmp_list : "";
            if (!cross_buf_reserve(&objlist, &objlist_cap, obj_pos + strlen(add) + 1)) {
                free(xmp_list);
                fprintf(stderr, "Error: out of memory building the cross-compile object list.\n");
                break;
            }
            snprintf(objlist + obj_pos, objlist_cap - obj_pos, "%s", add);
            obj_pos += strlen(add);
            free(xmp_list);
        }

        /* The modules' own @link flags and their @pkg_config --libs. A
         * cross link took none of them: `@link("-framework UIKit")` in a
         * `when target.platform == "ios"` arm was dropped, and the link
         * failed on the framework's symbols, or passed without a library
         * the program needs. The toolchain's own libraries (the tier-2 and
         * vendored ones decided above, -lm, -ldl, -lpthread) stay theirs. */
        {
            char* link_hdr = NULL;
            if (cross_read_aether_link_raw(c_file, &link_hdr) < 0) break;
            const char* mod_libs = get_aether_module_libs(c_file);
            if (!mod_libs) { free(link_hdr); break; }
            size_t cl = strlen(crossbuild_libs);
            int fits = 1;
            for (const char* t = link_hdr ? link_hdr : ""; *t && fits; ) {
                while (*t == ' ') t++;
                if (!*t) break;
                const char* st = t;
                while (*t && *t != ' ') t++;
                size_t tl = (size_t)(t - st);
                if (ae_link_token_managed(st, tl)) continue;
                int w2 = snprintf(crossbuild_libs + cl, sizeof(crossbuild_libs) - cl, " %.*s",
                                  (int)tl, st);
                if (w2 < 0 || (size_t)w2 >= sizeof(crossbuild_libs) - cl) fits = 0;
                else cl += (size_t)w2;
            }
            if (fits && mod_libs[0]) {
                int w2 = snprintf(crossbuild_libs + cl, sizeof(crossbuild_libs) - cl, " %s",
                                  mod_libs);
                if (w2 < 0 || (size_t)w2 >= sizeof(crossbuild_libs) - cl) fits = 0;
            }
            free(link_hdr);
            if (!fits) {
                fprintf(stderr, "Error: the modules' @link and @pkg_config flags do not fit the "
                                "cross link line (%zu bytes).\n", sizeof(crossbuild_libs));
                break;
            }
        }

        /* A module's @cflags/@pkg_config reach its own @source files only,
         * as on the native path: each compiles apart for the target with its
         * own module's flags, and the link takes the objects. */
        if (ae_sources[0] && has_source_flags_lines(c_file)) {
            char* srcs = strdup(get_aether_source_files(c_file));
            char* dirs = get_aether_include_dirs(c_file);
            ae_includes = get_aether_include_flags(c_file);   /* its buffer, refilled */
            char* base = srcs && dirs && ae_includes
                ? cross_strdup_printf("%s%s %s %s %s %s %s", sysroot_flag, lib_pic, opt, feature_defs,
                                   user_cflags, tc_include_flags(), dirs)
                : NULL;
            char* objs = base ? compile_module_sources_apart(cc_cmd, base, c_file, srcs) : NULL;
            char* own = objs ? extras_without_module_sources(extra, srcs) : NULL;
            free(scoped_ex);
            scoped_ex = own ? cross_strdup_printf("%s%s", own, objs) : NULL;
            free(own);
            free(objs);
            free(base);
            free(dirs);
            free(srcs);
            if (!scoped_ex) break;
            ex = scoped_ex;
        }

        /* Clear any stale output so the FreeBSD "output exists == linked"
         * success signal below can't be fooled by a prior build's binary. */
        remove(out_file);

        /* 2b. --emit=staticlib stops here: compile the program's own C to an
         *     object and archive it TOGETHER with the runtime objects, so the
         *     result is one self-contained .a. There is no link step — a
         *     static library is not linked, and running the linker would
         *     demand the `main` that lib-style codegen deliberately omits.
         *
         *     One archive rather than "libaether.a plus yours" is deliberate:
         *     Xcode drops a single file into "Link Binary With Libraries",
         *     and a split would make the app author responsible for getting
         *     two archives into the right order on the link line. */
        if (emit_staticlib) {
            char user_obj[2048];
            snprintf(user_obj, sizeof(user_obj), "%s/__aether_program.o", objdir);
            if (!cross_cmd_fmt(&cmd, &cmd_cap,
                "%s %s%s %s %s %s %s %s -c \"%s\" -o \"%s\"",
                cc_cmd, sysroot_flag, lib_pic, opt, feature_defs, user_cflags,
                tc_include_flags(), ae_includes, c_file, user_obj)) {
                fprintf(stderr, "Error: out of memory building the static-library compile command.\n");
                break;
            }
            if (run_cmd_show_warnings(cmd) != 0) {
                fprintf(stderr, "Error: compiling %s for %s failed.\n", c_file, ztriple);
                break;
            }
            /* The --extra files and the modules' `@source` C files (`ex`,
             * which the link steps below hand the compiler) go into the
             * archive as objects too. They were left out, so the archive of
             * a program importing contrib.quickjs had every qjs_* symbol
             * undefined while --emit=lib, which links `ex`, defined them
             * (servirtium-vcr asks/aether-staticlib-omits-source-files.md).
             * A source file is compiled with the program's own flags and an
             * object is archived as it is. An archive cannot be a member of
             * one, so it is named for the consumer to link beside this one. */
            char* src_objs = NULL;
            size_t src_cap = 0, src_pos = 0;
            bool src_ok = cross_buf_reserve(&src_objs, &src_cap, 1);
            if (src_ok) src_objs[0] = '\0';
            else fprintf(stderr, "Error: out of memory building the static-library object list.\n");
            const char* cursor = ex;
            char path[4096];
            int nsrc = 0;
            while (src_ok && extras_next(&cursor, path, sizeof(path))) {
                const char* dot = strrchr(path, '.');
                const char* sep = strrchr(path, '/');
                const char* bsep = strrchr(path, '\\');
                if (bsep && (!sep || bsep > sep)) sep = bsep;
                const char* ext = (dot && (!sep || dot > sep)) ? dot + 1 : "";
                char obj[4200];
                if (strcmp(ext, "o") == 0 || strcmp(ext, "obj") == 0) {
                    snprintf(obj, sizeof(obj), "%s", path);
                } else if (strcmp(ext, "a") == 0 || strcmp(ext, "lib") == 0) {
                    fprintf(stderr,
                        "Warning: %s is an archive, which a static library cannot hold; "
                        "link it beside %s.\n", path, out_file);
                    continue;
                } else {
                    /* Numbered, not named after the source: two modules may
                     * each ship a `util.c`. */
                    snprintf(obj, sizeof(obj), "%s/__aether_source_%d.o", objdir, nsrc++);
                    if (!cross_cmd_fmt(&cmd, &cmd_cap,
                        "%s %s%s %s %s %s %s %s -c \"%s\" -o \"%s\"",
                        cc_cmd, sysroot_flag, lib_pic, opt, feature_defs, user_cflags,
                        tc_include_flags(), ae_includes, path, obj)) {
                        fprintf(stderr, "Error: out of memory building the static-library compile command.\n");
                        src_ok = false;
                        break;
                    }
                    if (run_cmd_show_warnings(cmd) != 0) {
                        fprintf(stderr, "Error: compiling %s for %s failed.\n", path, ztriple);
                        src_ok = false;
                        break;
                    }
                }
                if (!cross_buf_reserve(&src_objs, &src_cap, src_pos + strlen(obj) + 4)) {
                    fprintf(stderr, "Error: out of memory building the static-library object list.\n");
                    src_ok = false;
                    break;
                }
                src_pos += (size_t)snprintf(src_objs + src_pos, src_cap - src_pos,
                                            " \"%s\"", obj);
            }
            if (!src_ok) {
                free(src_objs);
                break;
            }
            /* `ar rcs <out> <program>.o <sources' objs...> <runtime objs...>`.
             * The runtime objects are re-listed rather than the objdir
             * archive being copied: ar cannot nest archives portably, and an
             * .a of .a files is not linkable. */
            bool fmt_ok = cross_cmd_fmt(&cmd, &cmd_cap,
                "%s rcs \"%s\" \"%s\"%s %s", ar_cmd, out_file, user_obj, src_objs, objlist);
            free(src_objs);
            if (!fmt_ok) {
                fprintf(stderr, "Error: out of memory building the static-library archive command.\n");
                break;
            }
            if (run_cmd_show_warnings(cmd) != 0) {
                fprintf(stderr, "Error: archiving the static library for %s failed.\n", ztriple);
                break;
            }
            if (ae_import_link_flags()[0])
                fprintf(stderr, "Warning: %s imports compiled libraries, which a static library cannot "
                                "hold; link them beside it:%s\n", out_file, ae_import_link_flags());
            rc = 0;
            break;
        }

        /* --emit=lib on an ELF target (FreeBSD included) needs -shared -fPIC, or
         * the link runs as an executable: crt1.o is pulled in and ld.lld demands
         * a `main` a library has not got. FreeBSD is ELF, so it takes the same
         * flags Linux does — the Tier-A branch below computes this for
         * linux/macos/windows/wasm; the FreeBSD branch needs it too. Apple and
         * wasm have their own lib flags and are never on the FreeBSD path, so a
         * plain ELF `-shared -fPIC` is right for every fbsd_link case. (#1648 got
         * --emit=lib working for the Tier-A targets but never exercised FreeBSD,
         * which shipped no library until selaenium's cross build.) */
        /* -DAETHER_NO_LIB_MAIN: no entry point in a shared library (see the
         * Tier-A link below). */
        /* -Bsymbolic: the library keeps the runtime it carries (#3481). */
        const char* fbsd_lib_flags = emit_lib ? "-shared -fPIC -Wl,-Bsymbolic -DAETHER_NO_LIB_MAIN" : "";
        /* --size strips at link time as well: same GNU/LLD spellings the Tier-A
         * ELF/PE path uses (FreeBSD's ld.lld takes them). */
        const char* fbsd_size_link = !ae_build_size_mode() ? ""
            : "-Wl,--strip-all -Wl,--gc-sections";

        /* 3. Link the program against the archive. FreeBSD adds libthr and its
         *    platform libraries from the base sysroot. */
        if (fbsd_link[0]) {
            /* Platform -l names go AFTER libaether.a — it references their
             * symbols (casper's cap_*, openssl's SSL_*, …), so they must
             * follow it on the link line for ld.lld's single-pass resolution. */
            w = cross_cmd_fmt(&cmd, &cmd_cap,
                "%s %s %s%s %s %s %s %s %s %s \"%s\" %s \"%s/libaether.a\" %s %s -lm -o \"%s\" %s",
                cc_cmd, sysroot_flag, fbsd_lib_flags, soname_flag, fbsd_size_link, fbsd_link,
                opt, feature_defs, tc_include_flags(), ae_includes,
                c_file, ex, objdir, fbsd_platform_libs, crossbuild_libs, out_file, user_link) ? 1 : -1;
        } else {
            /* Tier A (linux/macos/windows): compact form + any CROSSBUILD_SYSROOT
             * Tier-2 libs AND the Windows system libs after libaether.a (it
             * references their symbols — BCryptGenRandom etc.). */
            /* --emit=lib on an Apple target produces a Mach-O dylib. It needs
             * -dynamiclib and an -install_name: without one the load command
             * records the BUILD path, and the dylib then fails to load from
             * inside an .app bundle. @rpath/<leaf> is what an Xcode "Embed
             * Frameworks" phase expects, and what the native macOS build sets
             * (install_name_tool -id after its link). This holds for a zig
             * macOS link on any host: Linux and FreeBSD have no
             * install_name_tool to fix it afterwards. */
            char apple_lib_flags[1152];
            apple_lib_flags[0] = '\0';
            if (is_apple && emit_lib) {
                const char* leaf = strrchr(out_file, '/');
                leaf = leaf ? leaf + 1 : out_file;
                snprintf(apple_lib_flags, sizeof(apple_lib_flags),
                         "-dynamiclib -install_name @rpath/%s", leaf);
            }
            /* A wasm --emit=lib is the same shape one target over: swap the
             * executable entry point for --no-entry and name the exports.
             * Without --no-entry wasm-ld demands a `main`, which a library
             * does not have. --gc-sections keeps the module to what the
             * exports actually reach. */
            char* wasm_lib_flags = NULL;
            if (strstr(ztriple, "wasm") && emit_lib) {
                wasm_lib_flags = wasm_export_flags(c_file, g_wasm_exports);
                if (!wasm_lib_flags) break;   /* out of memory, said */
            }
            /* A wasi library is a reactor, not a command. Left in command mode
             * zig links wasi-libc's startup object, which demands a `main` the
             * library has not got, and --no-entry does not stop it being
             * pulled in: `--emit=lib` for wasm32-wasi could not link at all.
             * Only wasi has an exec model to choose; freestanding has no libc
             * and rejects the flag. */
            const char* wasi_model = (emit_lib && strstr(ztriple, "wasi"))
                                         ? "-mexec-model=reactor " : "";
            /* --emit=lib on an ordinary ELF/PE target (#1648): the same
             * -fPIC -shared the native path uses, chosen by the TARGET
             * rather than by the host, since that is the whole point of
             * cross-compiling. Apple and wasm are handled above and keep
             * their own flags.
             *
             * Windows also needs --export-all-symbols, for the reason
             * #993 documents on the native path: GCC's auto-export
             * heuristic silently switches OFF as soon as any symbol
             * carries an explicit __declspec(dllexport) — an --extra C
             * shim is enough — and the aether_<name> catalog exports
             * then vanish from the .dll. On ELF they are exported by
             * default visibility, so the flag is Windows-only. */
            /* ...and a Windows DLL's IMPORT LIBRARY is named explicitly.
             * Left to itself zig names it after the first INPUT file, not
             * the output: linking app.c into libapp.dll wrote `app.lib`
             * beside it, and `-o appw` gave `appw.dll.lib`. A consumer
             * linking against libapp.dll looks for libapp.lib, so the
             * import library is the DLL's own stem + `.lib`. */
            const char* elf_name = "";
            char pe_lib_flags[2600];
            const char* elf_pe_lib_flags = "";
            if (emit_lib && !is_apple && !strstr(ztriple, "wasm")) {
                if (strstr(ztriple, "windows")) {
                    char implib[2048];
                    snprintf(implib, sizeof(implib), "%s", out_file);
                    size_t il = strlen(implib);
                    if (il >= 4 && strcasecmp(implib + il - 4, ".dll") == 0)
                        implib[il - 4] = '\0';
                    /* -DAETHER_LIB_META_WEAK= and -DAETHER_WEAK_DEF=: PE
                     * cannot export a weak definition, and this DLL is one
                     * TU, so the catalog's entry point, the outcome
                     * accessors and the string release are strong here, as
                     * on the native path (#2297). */
                    snprintf(pe_lib_flags, sizeof(pe_lib_flags),
                             "-shared -fPIC -Wl,--export-all-symbols "
                             "-DAETHER_LIB_META_WEAK= -DAETHER_WEAK_DEF= "
                             "-Wl,--out-implib,\"%s.lib\"", implib);
                    elf_pe_lib_flags = pe_lib_flags;
                } else {
                    /* -Bsymbolic: the library binds the runtime it carries
                     * to itself, not to an importing program's (#3481). */
                    elf_pe_lib_flags = "-shared -fPIC -Wl,-Bsymbolic";
                    elf_name = soname_flag;
                }
            }
            /* --size strips at link time as well as suppressing debug info
             * at compile time: --strip-all drops the symbol table and any
             * debug sections that survived, --gc-sections drops what nothing
             * reaches. Both apply to the runtime and stdlib objects too,
             * which is where the bulk of a cross artifact comes from. The
             * wasm library path already passes --gc-sections of its own; a
             * second copy is harmless. */
            /* Apple targets link with Apple's ld, which rejects
             * --strip-all/--gc-sections as unknown options; -x and
             * -dead_strip are the Mach-O equivalents. Everything else here
             * (ELF, PE, wasm) goes through an LLD that takes the GNU
             * spellings. */
            const char* size_link = !ae_build_size_mode() ? ""
                : (is_apple ? "-Wl,-x -Wl,-dead_strip"
                            : "-Wl,--strip-all -Wl,--gc-sections");
            w = cross_cmd_fmt(&cmd, &cmd_cap,
                "%s %s %s %s%s %s%s%s %s %s %s %s %s \"%s\" %s \"%s/libaether.a\" %s %s -o \"%s\" -lm %s",
                cc_cmd, sysroot_flag, apple_lib_flags, wasi_model,
                wasm_lib_flags ? wasm_lib_flags : "", elf_pe_lib_flags, elf_name,
                /* A shared library ae links carries no entry point; the weak
                 * main() a library build of a program defines is for an
                 * object someone links into an executable (codegen.c,
                 * emit_lib_weak_main). A static library keeps it. */
                (emit_lib && !emit_staticlib) ? " -DAETHER_NO_LIB_MAIN" : "", size_link,
                opt, feature_defs, tc_include_flags(), ae_includes, c_file, ex, objdir,
                crossbuild_libs, win_platform_libs, out_file, user_link) ? 1 : -1;
            free(wasm_lib_flags);
        }
        if (w < 0) {
            fprintf(stderr, "Error: out of memory building the cross-compile link command.\n");
            break;
        }
        if (run_cmd_show_warnings(cmd) != 0) {
            fprintf(stderr, "Error: cross-linking for %s failed.\n", ztriple);
            break;
        }
        rc = 0;
    } while (0);

    free(cmd);
    free(objlist);
    free(scoped_ex);
    free(user_link);
    free(soname_flag);

    /* Best-effort removal of the temp object tree. A failure here does not
       affect the build result, but the status must be consumed: glibc marks
       system() warn_unused_result, and gcc does not accept a (void) cast as
       suppression the way clang does. */
    char rmcmd[1100];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf \"%s\"", objdir);
    if (system(rmcmd) != 0) {
        fprintf(stderr, "Warning: could not remove temporary object dir %s\n", objdir);
    }
    return rc;
}
