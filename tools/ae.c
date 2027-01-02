// ae - Unified Aether CLI tool
// The single entry point for the Aether programming language.
//
// Usage:
//   ae init <name>          Create a new Aether project
//   ae run [file.ae]        Compile and run a program
//   ae build [file.ae]      Compile to executable
//   ae test [file|dir]      Run tests
//   ae add <package>        Add a dependency
//   ae repl                 Start interactive REPL
//   ae fmt [file]           Format source code
//   ae version              Show version
//   ae help                 Show help

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>     // gc_stale_cache_tmp age gate (#1032)


#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <process.h>   // getpid() / _getpid() on MinGW and MSVC
#define PATH_SEP "\\"
#define EXE_EXT ".exe"
#define mkdir_p(path) _mkdir(path)
// MSVC uses _popen/_pclose; MinGW maps popen/pclose but be explicit
#ifndef popen
#  define popen  _popen
#  define pclose _pclose
#endif
// MinGW exposes getpid() in <process.h>; MSVC only has _getpid()
#ifndef getpid
#  define getpid _getpid
#endif
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <signal.h>
#include <spawn.h>
#include <libgen.h>
#include <dirent.h>
#include <dlfcn.h>            /* `ae lib-info` opens a `--emit=lib` artifact via dlopen + dlsym */
#define PATH_SEP "/"
#define EXE_EXT ""
#define mkdir_p(path) mkdir(path, 0755)
extern char** environ;
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif
#if defined(__FreeBSD__) || defined(__NetBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#ifdef __FreeBSD__
#include <glob.h>
#endif

/* Shared header — AETHER_LIB_DIRS_MAX + AETHER_LIB_PATH_SEP_CHAR.
 * Pulled in early so the Toolchain struct can size its lib_dirs
 * array with the same cap the compiler enforces. Lives in
 * `compiler/aether_lib_path.h` (a tiny no-AST-deps header) so this
 * include is light. Issue #413. */
#include "../compiler/codegen/c_units.h"      /* #4174: C_UNITS_MAX */
#include "../compiler/aether_lib_path.h"
#include "../compiler/aether_lib_strings.h"   /* #3481: what a library value holds, read as codegen reads it */
#include "../compiler/aether_source_text.h"
#include "../compiler/aether_toolchain_asan.h"  /* #3539: the sweep leak-checks programs, not ae */

#include "apkg/toml_parser.h"
#include "ae_help.h"
#include "ae_fmt.h"
#include "ae_sha256.h"
#include "../runtime/aether_abi.h"   /* #2957: the runtime ABI this ae links programs against */
#include "ae_bindgen.h"
#include "ae_line.h"
#include "ae_release_platform.h"

// Version is set by Makefile from VERSION file
#ifndef AETHER_VERSION
#define AETHER_VERSION "0.0.0-dev"
#endif
#define AE_VERSION AETHER_VERSION

/* Buffer size for assembled gcc/aetherc command lines. Must hold the full
 * link command: cc + one -I per std/ subdirectory (100+ and growing as std
 * modules are added) + the -L/-l tail + I/O paths. On macOS CI the toolchain
 * lives under a long temp path (/var/folders/.../T/tmp.XXXX/inst/current/...),
 * so every -I carries that prefix; the old 16 KiB buffer truncated the link
 * command there (dropping -L lib) once enough std dirs existed. 64 KiB leaves
 * generous headroom. The command runners (run_command) use the same
 * size so a large command isn't re-truncated when handed off. */
/* AE_CMD_BUF lives in ae_internal.h so every caller agrees on it. */

// --------------------------------------------------------------------------
// Cross-platform temp directory
// --------------------------------------------------------------------------
const char* get_temp_dir(void) {
#ifdef _WIN32
    const char* t = getenv("TEMP");
    if (!t) t = getenv("TMP");
    if (!t) t = ".";
    return t;
#else
    const char* t = getenv("TMPDIR");
    if (t && t[0]) return t;
    return "/tmp";
#endif
}

// --------------------------------------------------------------------------
// Toolchain state
// --------------------------------------------------------------------------

#include "ae_internal.h"

Toolchain tc = {0};

/* Append a directory (or a separator-string of directories) to
 * `tc.lib_dirs`. Used by every `--lib <X>` flag site so that
 * repeated flags AND separator-strings both end up as discrete
 * entries in the list:
 *
 *    `--lib a --lib b`        → [a, b]
 *    `--lib a:b`              → [a, b]   (POSIX separator)
 *    `--lib "a;b"`            → [a, b]   (Windows separator)
 *    `--lib a:b --lib c`      → [a, b, c]
 *
 * Storing as a list (rather than a separator-string buffer) means
 * the aetherc command we build later emits one `--lib X` per entry
 * — no separator-string has to survive shell quoting through
 * system(). cmd.exe + MSYS2's joint handling of `;` inside double
 * quotes is uneven; one-flag-per-entry sidesteps the entire
 * surface. Dedup is O(N) over the cap-of-8 list. Issue #413. */
static void tc_lib_dir_append_one(const char* dir) {
    if (!dir || !dir[0]) return;
    /* Normalise trailing slash — matches the compiler-side
     * `module_add_lib_dir` normalisation so dedup catches
     * `./lib` vs `./lib/` cleanly. ALSO translate MSYS2 POSIX-form
     * paths (`/d/foo`) to native Windows form (`D:/foo`) so a
     * `;`-joined path-list and a sequence of flags end up
     * byte-identical regardless of how MSYS2 handled the argv.
     * `aether_lib_path_normalize` only copies on POSIX. The whole
     * path (#2539): a 256-byte copy cut a longer one, so the key and
     * the compiler searched a directory the user never named. */
    char* norm = aether_lib_path_normalize(dir);
    if (!norm) {
        fprintf(stderr, "Error: out of memory adding the --lib directory '%s'\n", dir);
        exit(1);
    }
    for (int i = 0; i < tc.lib_dir_count; i++) {
        if (strcmp(tc.lib_dirs[i], norm) == 0) { free(norm); return; }
    }
    if (tc.lib_dir_count >= AETHER_LIB_DIRS_MAX) {
        fprintf(stderr,
            "warning: --lib search path is full (max %d entries); "
            "ignoring '%s'\n", AETHER_LIB_DIRS_MAX, norm);
        free(norm);
        return;
    }
    tc.lib_dirs[tc.lib_dir_count++] = norm;
}

/* #3504: the module search chain as the compiler walks it: the project's
 * lib/ first, then the --lib, AETHER_LIB_DIR and dependency directories
 * (tc.lib_dirs), which add to it rather than replace it. Written to `out`,
 * which holds AETHER_LIB_DIRS_MAX + 1; returns how many. */
int tc_lib_chain(const char** out) {
    int n = 0;
    out[n++] = AETHER_DEFAULT_LIB_DIR;
    for (int i = 0; i < tc.lib_dir_count; i++)
        if (strcmp(tc.lib_dirs[i], AETHER_DEFAULT_LIB_DIR) != 0) out[n++] = tc.lib_dirs[i];
    return n;
}

void tc_lib_dir_append(const char* spec) {
    if (!spec || !spec[0]) return;
    /* Split on the platform separator and append each piece. Empty
     * segments (trailing/leading/double separators) are silently
     * skipped — matches Java -cp and PATH semantics. */
    const char* cur = spec;
    while (*cur) {
        const char* next = strchr(cur, AETHER_LIB_PATH_SEP_CHAR);
        size_t len = next ? (size_t)(next - cur) : strlen(cur);
        if (len > 0) {
            char* seg = (char*)malloc(len + 1);
            if (!seg) {
                fprintf(stderr, "Error: out of memory reading the --lib path\n");
                exit(1);
            }
            memcpy(seg, cur, len);
            seg[len] = '\0';
            tc_lib_dir_append_one(seg);
            free(seg);
        }
        if (!next) break;
        cur = next + 1;
    }
}

/* AETHER_LIB_DIR joins the search chain where --lib would have, when no
 * --lib was typed: one rule for every lookup that walks tc.lib_dirs, the
 * binary-library probe (ae_find_binimport_so) as much as the source probe,
 * the cache key and the compiler's flags. Decided once per command, before
 * [dependencies] and the binary imports' stub directory join the chain:
 * asked later (it was asked first by the cache key, after the binary-import
 * prepass), the variable was never searched for a binary library, which
 * `--lib` found by its file name (lib<name>.so), and a project with
 * dependencies dropped it altogether, since any entry there counted as a
 * typed --lib. */
void tc_lib_dirs_seed_from_env(void) {
    static int decided = 0;
    if (decided) return;
    decided = 1;
    if (tc.lib_dir_count > 0) return;
    const char* env = getenv("AETHER_LIB_DIR");
    if (env && *env) tc_lib_dir_append(env);
}

/* The ` --lib "<dir>"` search-path flags (one per `tc.lib_dirs` entry), in a
 * string the caller frees. Same one-flag-per-entry shape build_aetherc_cmd
 * emits; see the #413 rationale there. A diagnostic/inspect aetherc run must
 * resolve imports against the SAME search path as the real compile, or a
 * bare-name module that only `--lib` makes resolvable is reported
 * "unresolved" by the prepass even though the build itself resolves it fine
 * (the FreeBSD cross-build red herring: cross_uses_unsupported_module's
 * inspect ran without --lib and printed a spurious `unresolved import` that
 * looked like `--lib` being target-dropped). Every flag, whatever the paths'
 * length (#2539): a 2304-byte list dropped the directories past it, and the
 * compile searched fewer than it was given. */
static char* tc_lib_flags(void) {
    size_t cap = 1;
    for (int i = 0; i < tc.lib_dir_count; i++) cap += strlen(tc.lib_dirs[i]) + 10;
    char* out = (char*)malloc(cap);
    if (!out) {
        fprintf(stderr, "Error: out of memory building the --lib flags\n");
        exit(1);
    }
    size_t off = 0;
    out[0] = '\0';
    for (int i = 0; i < tc.lib_dir_count; i++)
        off += (size_t)snprintf(out + off, cap - off, " --lib \"%s\"", tc.lib_dirs[i]);
    return out;
}

// --with=<caps> forwarded verbatim to aetherc. Empty by default; set
// by cmd_build's arg loop when the user passes `--with=fs` etc. Just
// a string because the aetherc side owns parsing and validation.
static char g_with_caps[128] = "";
/* " --binimport-stub-dir=<dir>" for each binary-import stub directory this
 * build generated (defined with the stub bookkeeping below). */
static char* ae_binimport_stub_flags(void);
/* The --target of the current build, for the compile-time `target.os` /
 * `target.arch` aetherc reports to `when` (cross_target_os_arch). NULL for a
 * native build. Set by cmd_build before build_aetherc_cmd runs. */
static const char* g_build_target = NULL;

/* -D NAME build symbols, accumulated as the flags they will become on the
 * aetherc line. `when defined(NAME)` tests them, and a region that loses is
 * dropped from the AST, so this is what decides whether a subsystem is in the
 * binary at all (#1527). Names come from the command line and from
 * aether.toml's `[build] defines`. */
/* The -D symbols, as the compile commands pass them (` -D "NAME"` each),
 * grown as symbols are added: a fixed 1 KB warned and dropped the ones past
 * it, and the build went on to make a different program (#2546). */
static char* g_defines = NULL;
static size_t g_defines_len = 0, g_defines_cap = 0;

static const char* defines_flags(void) { return g_defines ? g_defines : ""; }

static char* ae_strdup_printf(const char* fmt, ...);

static const char* get_link_flags(void);

/* The cache key must see every input that changes the emitted binary but is
 * not the source text: the -D symbols (two builds of one source with different
 * -D produce different binaries, and without this the second is served the
 * first's artifact and the region silently comes back), and the manifest's
 * `[build] cflags` / `link_flags`, which go straight onto the gcc line. The
 * flags were missing: staging an aether.toml that adds `-fsanitize=address`
 * over an already-built tree printed "Built (cache hit)" and handed back the
 * uninstrumented binary, so a sanitizer run measured nothing at all. Same
 * silent-staleness shape as the --trace miss below. */
/* `base` with the -D symbols and the manifest's flags, whole: a salt cut at
 * a fixed buffer's end left what was cut out of the key, and two builds that
 * differed only there shared one cache entry (#2546). The result lives for
 * the process (it is `base` itself, or a string never freed), since a build
 * computes its key again from the same salt; NULL when `base` is NULL or
 * memory runs out, which compute_cache_key takes as "no key". */
static const char* ae_define_salt(const char* base) {
    if (!base) return NULL;
    const char* cf = get_cflags();
    const char* lf = get_link_flags();
    if (!g_defines_len && !cf[0] && !lf[0]) return base;
    return ae_strdup_printf("%s%s|cf=%s|lf=%s", base, defines_flags(), cf, lf);
}

static void ae_define_append(const char* name) {
    if (!name || !*name) return;
    size_t need = g_defines_len + strlen(name) + 7;   /* ` -D "` + `"` + NUL */
    if (need > g_defines_cap) {
        size_t cap = g_defines_cap ? g_defines_cap : 256;
        while (cap < need) cap *= 2;
        char* grown = (char*)realloc(g_defines, cap);
        if (!grown) {
            /* A build without the symbol is another program: stop. */
            fprintf(stderr, "Error: out of memory adding -D %s\n", name);
            exit(1);
        }
        g_defines = grown;
        g_defines_cap = cap;
    }
    g_defines_len += (size_t)snprintf(g_defines + g_defines_len, g_defines_cap - g_defines_len,
                                      " -D \"%s\"", name);
}

/* `-D NAME` / `-DNAME` at argv[*i]: append the symbol and advance past it.
 * Returns 1 when the argument was a -D (consumed), 0 when it was not, -1
 * when `-D` came last with no name (reported). One parser for every command
 * that compiles — run, build, check, test — so a symbol means the same thing
 * to each of them; aetherc owns the validation and the reject message. */
static int ae_define_arg(int argc, char** argv, int* i) {
    if (strncmp(argv[*i], "-D", 2) != 0) return 0;
    const char* dname = argv[*i] + 2;
    if (!*dname) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "Error: -D needs a symbol name\n");
            return -1;
        }
        dname = argv[++*i];
    }
    ae_define_append(dname);
    return 1;
}

// --emit=<exe|lib|both> for the current build. Set by cmd_build before
// build_aetherc_cmd / build_gcc_cmd run; both helpers read these globals
// to decide what flags to emit.
static bool g_emit_exe = true;
static bool g_emit_lib = false;
/* #2297: link against the shared runtime (build/shared, lib/aether/shared)
 * instead of the static archive, so a program and the binary libraries it
 * imports run on one runtime. Set by --shared-runtime, and by a binary
 * import of a library built that way. */
static bool g_shared_runtime = false;
/* #2297: a binary library this build imports runs actors (catalog >= 1.7).
 * The compiler is told (--lib-actors): a program's main() runs the scheduler
 * for them, and a library's catalog passes the fact on to its importers. */
static bool g_binimport_actors = false;
static bool g_bce_lines = false;
static bool g_contract_lines = false;   /* --contract-lines (#4192) */
static bool g_stack_check = false;      /* --stack-check */
static bool g_null_check = false;       /* --null-check (#4272) */
/* The report flags aetherc is run with, and the checks asked for. */
static const char* report_flags(void) {
    static char flags[96];
    snprintf(flags, sizeof(flags), "%s%s%s%s", g_bce_lines ? " --bce-lines" : "",
             g_contract_lines ? " --contract-lines" : "", g_stack_check ? " --stack-check" : "",
             g_null_check ? " --null-check" : "");
    return flags;
}
static bool g_emit_csrc = false;  // #996 --emit=csrc: emit .c + catalog .h, no gcc
/* --emit=staticlib: one .a holding the program's objects AND the runtime +
 * stdlib objects, rather than a shared library. iOS is the motivating target:
 * Apple forbids third-party dynamic libraries in App Store binaries, so the
 * dylib --emit=lib produces cannot ship — the app must link Aether statically.
 * Cross-only for now; the native path keeps its .so/.dylib shapes. */
static bool g_emit_staticlib = false;

/* Explicit wasm export list, from --export=<sym> (repeatable) or
 * --exports=a,b,c. REPLACES the catalog-derived set when present rather than
 * adding to it.
 *
 * The default for a wasm --emit=lib is every function the module's catalog
 * declares — the module already states its own ABI, so no flag is needed for
 * the common case. This override exists because a wasm surface can be a
 * deliberate SUBSET of the full ABI: html-sanitizer defines 34 hs_embed_*
 * functions and exports 16 of them to wasm, omitting the callback registrars
 * (they take C function pointers, which need a table/trampoline to cross the
 * boundary) and the DOM-walk accessors (out of scope for a browser build).
 * Exporting all 34 would bloat the module and publish an ABI that cannot be
 * called from JS.
 *
 * Replace-only, not additive: a consumer enumerates the exact set it wants,
 * and "all minus some" cannot be expressed by adding. */
char g_wasm_exports[8192] = "";   /* extern: read by ae_cross.c */
/* Set for a wasm --emit=lib so build_aetherc_cmd also asks for the catalog;
 * without it the export set has no source and the module ships only
 * malloc/free. */
static bool g_wasm_lib_wants_catalog = false;
static int  g_export_count = 0;

static void add_export_sym(const char* sym) {
    if (!sym || !*sym) return;
    size_t used = strlen(g_wasm_exports);
    int w = snprintf(g_wasm_exports + used, sizeof(g_wasm_exports) - used,
                     "%s%s", used ? "," : "", sym);
    if (w < 0 || (size_t)w >= sizeof(g_wasm_exports) - used) {
        fprintf(stderr, "warning: export list full; '%s' was dropped\n", sym);
        g_wasm_exports[used] = '\0';
        return;
    }
    g_export_count++;
}
/* #1243: --emit=obj compiles straight to a .o. A build that checks in only
 * handwritten Aether can then treat the generated C as a build artifact in a
 * temp dir, instead of committing it and risking a plain `make` linking stale
 * generated code after an .ae edit. */
static bool g_emit_obj = false;
/* #1333: `ae build --trace` compiles the program AND the runtime with
 * -DAETHER_TRACE, so message tracing exists in that one binary. Tracing is a
 * compile-time gate rather than a runtime flag because message send is the
 * runtime's core loop; the default build must carry no tracing code at all,
 * not a branch that is usually false. */
static bool g_trace = false;

// Extra link flags accumulated by the binary-import prepass: when a
// program `import`s a precompiled `--emit=lib` artifact (libfoo.so),
// `prepare_binary_imports` generates an Aether interface stub for it
// and records the .so path + rpath here so build_gcc_cmd links it.
// Empty for the common all-source build. On Windows it carries the DLL
// paths alone (PE has no rpath; the DLLs are staged next to the output).
// Grown as needed (#2543): a 4 KB buffer dropped the libraries past it.
static char* g_binimport_link = NULL;
static const char* binimport_link(void) { return g_binimport_link ? g_binimport_link : ""; }
const char* ae_import_link_flags(void) { return binimport_link(); }

// Extra link flags accumulated by the host-bridge import prepass: when
// a program `import`s `contrib.host.<lang>`, the bridge's static lib
// (libaether_host_<lang>.a) must be on the link line or the produced
// binary fails at runtime with `undefined symbol: <lang>_run` (the
// BRIDGE symbol, not the host language's). The user previously had to
// repeat themselves with `link_flags = "-laether_host_<lang>"` in
// aether.toml — same information twice. Driven entirely by the import,
// so a pure-Aether program with no `contrib.host.*` imports does NOT
// link any bridge .a (critical: blanket-linking would force a
// hello-world binary to carry a bridge it never calls). Empty unless
// `prepare_host_bridge_imports` found a match. Not POSIX-only any more: the
// bridges DO build on Windows, and this used to be guarded out there, which
// left a bridge import linking against nothing. The bridges left here are
// stunt (the test double) and aether; the language bridges live in
// aether-guest-languages, which links its own C.
static char g_host_bridge_link[2048] = "";

// Mirror of runtime/aether_lib_meta.h's catalog structs, kept
// layout-compatible so `ae` can dlopen a `--emit=lib` artifact and walk
// its `aether_lib_meta()` without including the runtime header. Used by
// both `ae lib-info` and the binary-import prepass below. Updates to the
// schema must touch BOTH this declaration and the canonical header.
typedef struct {
    const char* aether_name;
    const char* c_symbol;
    const char* signature;
    const char* source_file;
    int         source_line;
} _AeLibInfoFn;

typedef struct {
    const char* name;
    const char* type;
} _AeLibInfoCap;

typedef struct {
    const char* name;
    const char* role;
    const char* enclosing_export;
    const char* signature;
    int         capture_count;
    const _AeLibInfoCap* captures;
    const char* source_file;
    int         source_line;
} _AeLibInfoClosure;

typedef struct {
    const char* name;
    const char* type;
    const char* value;
} _AeLibInfoConst;

typedef struct {
    const char* name;
    const char* type;
    const char* flags;
} _AeLibInfoField;

typedef struct {
    const char* name;
    const char* kind;
    int         field_count;
    const _AeLibInfoField* fields;
    const char* source_file;
    int         source_line;
} _AeLibInfoStruct;

typedef struct {
    const char* schema_version;
    const char* aether_version;
    const char* primary_source;
    int         function_count;
    const _AeLibInfoFn* functions;
    int         closure_count;
    const _AeLibInfoClosure* closures;
    int         constant_count;
    const _AeLibInfoConst* constants;
    int         struct_count;              /* schema >= 1.3 */
    const _AeLibInfoStruct* structs;       /* schema >= 1.3 */
    const char* const* source_signatures;  /* schema >= 1.3, parallel to functions */
    const char* const* function_modules;   /* schema >= 1.4, parallel to functions */
    const char* const* constant_modules;   /* schema >= 1.4, parallel to constants */
    const char* runtime;                   /* schema >= 1.5: "shared" or NULL */
    const char* const* closure_modules;    /* schema >= 1.6, parallel to closures */
    int         actors;                    /* schema >= 1.7: the library runs actors */
    const unsigned char* closure_config_unused; /* schema >= 1.8, parallel to closures */
    const char* string_release;            /* schema >= 1.9: gives back a returned string */
    const char* outcome;                   /* schema >= 1.10: the outcome accessor (#2956) */
    int         host_abi;                  /* schema >= 1.11 (#2957): libaether.h's level */
    const char* runtime_abi;               /* schema >= 1.11: aether_abi.h's id it was compiled for */
    const char* requires;                  /* schema >= 1.11: the duties of its importer */
    const char* const* struct_modules;     /* schema >= 1.12, parallel to structs */
    const char* const* struct_names;       /* schema >= 1.12, parallel to structs */
    const char* const* closure_factories;  /* schema >= 1.13, parallel to closures */
    int         distinct_count;            /* schema >= 1.14 (#4101): exported distinct types */
    const char* const* distinct_names;     /* schema >= 1.14 */
    const char* const* distinct_bases;     /* schema >= 1.14, parallel to distinct_names */
    const char* const* distinct_modules;   /* schema >= 1.14, parallel to distinct_names */
    int         embedded_count;            /* schema >= 1.15 (#4097): modules whose state it holds */
    const char* const* embedded_modules;   /* schema >= 1.15 */
    const char* const* quote_trees;        /* schema >= 1.16 (#4138): per function, or NULL */
    int         enum_count;                /* schema >= 1.18 (#4260): its enums */
    const char* const* enum_names;         /* schema >= 1.18 */
    const char* const* enum_modules;       /* schema >= 1.18, parallel to enum_names */
    const char* const* enum_source_names;  /* schema >= 1.18, parallel to enum_names */
    const char* const* enum_members;       /* schema >= 1.18, parallel to enum_names */
} _AeLibInfoMeta;

/* The catalog's schema minor ("1.<minor>"). A reader may touch a field only
 * when the artifact's minor is at least the one that appended it: an older
 * artifact's struct ends before the newer fields. */
static int ae_lib_meta_minor(const _AeLibInfoMeta* m) {
    if (!m || !m->schema_version || strncmp(m->schema_version, "1.", 2) != 0) return 0;
    return atoi(m->schema_version + 2);
}

/* #2957: the duties this importer performs, by the names a 1.11 catalog's
 * `requires` lists them. A catalog at 1.10 or before carries no list: what
 * its minor appended is what it requires, and this importer performs all
 * of those. Any other name is a duty this importer does not know: the
 * library is refused, never used without it. */
static const char* const k_ae_import_duties[] = {
    "outcome_check",    /* 1.10: the outcome read after every call, a failure raised */
    "string_release",   /* 1.9: a returned string given back to the library */
    "shared_runtime",   /* 1.5: the program links the shared runtime */
    "runtime_abi",      /* 1.11: that runtime's ABI is the library's */
    "actors",           /* 1.7: the program runs the scheduler */
    "own_runtime",      /* #3481: the library keeps its own runtime, so what needs
                         * one runtime is refused (ae_refuse_split_ownership) and
                         * its actors' in-flight messages are warned of */
    "module_structs",   /* 1.12: a package library's structs are declared in
                         * their own modules, under their source names */
    "builder_factory",  /* 1.13: a builder's config is made with the factory
                         * its record names, not a map */
    "distinct_types",   /* 1.14: the stub declares the library's distinct
                         * types, which its source signatures name, and
                         * imports std.quote for a quote.Tree parameter */
    "quote_trees",      /* 1.16: the stub carries each @quotable export's
                         * tree (`const __aeq_<fn>`), which the compiler
                         * takes as the function's quote helper (#4138) */
    "package_names",    /* 1.17: a struct's field names its distinct type,
                         * which the stub declares, and a call default a
                         * function of another module of the package */
    "enums",            /* 1.18: a signature or a field names an enum, which
                         * its module's stub declares (#4260) */
};

#define AE_CATALOG_MINOR_KNOWN 18

/* An unsigned field of n bytes of an ELF file, in its byte order. */
static uint64_t ae_elf_field(const unsigned char* p, int n, int big) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)p[big ? n - 1 - i : i] << (8 * i);
    return v;
}

/* `n` bytes at `at`, or 0. An offset past LONG_MAX is refused. */
static int ae_file_read_at(FILE* f, uint64_t at, void* out, size_t n) {
    return at <= (uint64_t)LONG_MAX && fseek(f, (long)at, SEEK_SET) == 0 && fread(out, 1, n, f) == n;
}

/* What the dynamic segment of an ELF library says of it: whether it binds
 * the definitions it holds to itself, and its own name. */
typedef struct {
    int binds_own;     /* DT_SYMBOLIC, or DF_SYMBOLIC in DT_FLAGS */
    char soname[512];  /* DT_SONAME, "" when it has none */
} AeElfDynamic;

/* Read from the headers and dynamic segment of the file at `path`, for any
 * machine and on any host. 0 when it is no ELF library or cannot be read. */
static int ae_elf_dynamic(const char* path, AeElfDynamic* out) {
    memset(out, 0, sizeof(*out));
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char eh[64];
    int ok = 0;
    size_t got = fread(eh, 1, sizeof(eh), f);
    int is64 = got > 4 && eh[4] == 2;
    /* The whole header of its class, and a byte order it names. */
    if (got >= (size_t)(is64 ? 64 : 52) && memcmp(eh, "\x7f" "ELF", 4) == 0 &&
        (eh[4] == 1 || eh[4] == 2) && (eh[5] == 1 || eh[5] == 2)) {
        int big = eh[5] == 2;
        int word = is64 ? 8 : 4;
        uint64_t phoff = ae_elf_field(eh + (is64 ? 32 : 28), word, big);
        int phentsize = (int)ae_elf_field(eh + (is64 ? 54 : 42), 2, big);
        int phnum = (int)ae_elf_field(eh + (is64 ? 56 : 44), 2, big);
        size_t phsize = is64 ? 56 : 32;
        unsigned char ph[56];
        /* PN_XNUM (0xffff) keeps the real count elsewhere: not read here. */
        if (phnum == 0xffff || phentsize < (int)phsize || phoff > (uint64_t)LONG_MAX) phnum = 0;
        unsigned char* dyn = NULL;
        uint64_t size = 0;
        for (int i = 0; i < phnum && !dyn; i++) {
            if (!ae_file_read_at(f, phoff + (uint64_t)i * (uint64_t)phentsize, ph, phsize)) break;
            if (ae_elf_field(ph, 4, big) != 2) continue;   /* PT_DYNAMIC */
            uint64_t off = ae_elf_field(ph + (is64 ? 8 : 4), word, big);
            size = ae_elf_field(ph + (is64 ? 32 : 16), word, big);
            /* An empty dynamic segment says nothing: left unknown. */
            if (size < (uint64_t)(2 * word) || size > (1u << 20)) break;
            dyn = (unsigned char*)malloc((size_t)size);
            if (!dyn) break;
            ok = ae_file_read_at(f, off, dyn, (size_t)size);
        }
        uint64_t strtab = 0, soname = 0;
        int named = 0;
        for (uint64_t k = 0; ok && k + (uint64_t)(2 * word) <= size; k += (uint64_t)(2 * word)) {
            uint64_t tag = ae_elf_field(dyn + k, word, big);
            uint64_t val = ae_elf_field(dyn + k + word, word, big);
            if (tag == 0) break;                                  /* DT_NULL */
            if (tag == 16) out->binds_own = 1;                    /* DT_SYMBOLIC */
            if (tag == 30 && (val & 0x2)) out->binds_own = 1;     /* DT_FLAGS, DF_SYMBOLIC */
            if (tag == 5) strtab = val;                           /* DT_STRTAB */
            if (tag == 14) { soname = val; named = 1; }           /* DT_SONAME */
        }
        free(dyn);
        /* The string table is given by its address: the segment that loads it
         * says where that is in the file. */
        for (int i = 0; ok && named && i < phnum; i++) {
            if (!ae_file_read_at(f, phoff + (uint64_t)i * (uint64_t)phentsize, ph, phsize)) break;
            if (ae_elf_field(ph, 4, big) != 1) continue;   /* PT_LOAD */
            uint64_t off = ae_elf_field(ph + (is64 ? 8 : 4), word, big);
            uint64_t addr = ae_elf_field(ph + (is64 ? 16 : 8), word, big);
            uint64_t filesz = ae_elf_field(ph + (is64 ? 32 : 16), word, big);
            if (strtab < addr || strtab - addr >= filesz || soname >= filesz) continue;
            uint64_t at = off + (strtab - addr) + soname;
            if (at <= (uint64_t)LONG_MAX && fseek(f, (long)at, SEEK_SET) == 0) {
                size_t n = fread(out->soname, 1, sizeof(out->soname) - 1, f);
                out->soname[n] = '\0';
            }
            break;
        }
    }
    fclose(f);
    return ok;
}

/* #3481: 1 when the ELF library at `path` binds the definitions it holds to
 * itself (linked -Bsymbolic, as `ae` links a library with a runtime of its
 * own since #3481), 0 when it does not, -1 when it is no ELF library or
 * cannot be read. One that does not binds the runtime it carries to the
 * program's when the program exports one (an `ae build` program is linked
 * -rdynamic), and so runs on the program's runtime. */
static int ae_elf_binds_own(const char* path) {
    AeElfDynamic d;
    return ae_elf_dynamic(path, &d) ? d.binds_own : -1;
}

/* A library's catalog against this importer (#2957): 0 when it can be used;
 * otherwise each reason on stderr, naming what is missing, both versions and
 * the fix, and -1. Called before anything of the library is used. */
static int ae_lib_check_compat(const _AeLibInfoMeta* m, const char* so_path) {
    const char* schema = m && m->schema_version ? m->schema_version : "(none)";
    const char* built_by = m && m->aether_version ? m->aether_version : "(unknown)";
    if (!m || !m->schema_version || strncmp(m->schema_version, "1.", 2) != 0) {
        fprintf(stderr, "Error: %s: its catalog is schema %s, and this ae (%s) reads schema 1 only\n"
                        "       Rebuild the library with this Aether, or import it with an ae of its own version.\n",
                so_path, schema, AETHER_VERSION);
        return -1;
    }
    int minor = ae_lib_meta_minor(m);
    int refused = 0;
    if (minor >= 11 && m->requires) {
        const char* p = m->requires;
        while (*p) {
            const char* e = strchr(p, ',');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            int known = 0;
            for (size_t k = 0; k < sizeof(k_ae_import_duties) / sizeof(k_ae_import_duties[0]); k++)
                if (strlen(k_ae_import_duties[k]) == n && strncmp(k_ae_import_duties[k], p, n) == 0) known = 1;
            if (!known && n > 0) {
                fprintf(stderr, "Error: %s requires `%.*s` of its importer, which this ae does not perform\n"
                                "       The library was built by Aether %s (catalog %s); this ae is %s (catalog 1.%d).\n"
                                "       Import it with an ae of version %s or newer, or rebuild the library with this one.\n",
                        so_path, (int)n, p, built_by, schema, AETHER_VERSION, AE_CATALOG_MINOR_KNOWN, built_by);
                refused = 1;
            }
            p += n + (e ? 1 : 0);
        }
    }
    int shared = minor >= 5 && m->runtime && strcmp(m->runtime, "shared") == 0;
    if (shared && minor < 11) {
        fprintf(stderr, "Error: %s runs on the shared runtime, and was built by Aether %s (catalog %s, host ABI level 0),\n"
                        "       which records no runtime ABI: it cannot be checked against this one (%s).\n"
                        "       Rebuild the library with this Aether.\n",
                so_path, built_by, schema, AETHER_RUNTIME_ABI_ID);
        refused = 1;
    } else if (shared && (!m->runtime_abi || strcmp(m->runtime_abi, AETHER_RUNTIME_ABI_ID) != 0)) {
        fprintf(stderr, "Error: %s was made for the Aether runtime %s, and this ae links the shared runtime %s\n"
                        "       Rebuild the library with this Aether, or build the program with the library's.\n",
                so_path, m->runtime_abi ? m->runtime_abi : "(none)", AETHER_RUNTIME_ABI_ID);
        refused = 1;
    }
    /* #3481: a library with a runtime of its own, linked before `ae` bound
     * one to itself on ELF, binds to the program's (an `ae build` program
     * exports its runtime) and so runs on a runtime of another version than
     * the one it was made for: its first call would refuse, and the program
     * end on the panic. Refused here instead, naming the rebuild. */
    else if (!shared && minor >= 11 && m->runtime_abi &&
             strcmp(m->runtime_abi, AETHER_RUNTIME_ABI_ID) != 0 && ae_elf_binds_own(so_path) == 0) {
        fprintf(stderr, "Error: %s carries the Aether runtime %s, but was linked by Aether %s to run on\n"
                        "       the program's runtime instead, and this program's is %s.\n"
                        "       Rebuild the library with this Aether (it then keeps its own runtime), or with\n"
                        "       `ae build --emit=lib --shared-runtime`.\n",
                so_path, m->runtime_abi, built_by, AETHER_RUNTIME_ABI_ID);
        refused = 1;
    }
    return refused ? -1 : 0;
}

// --coverage: when set, build_gcc_cmd appends `--coverage` to the gcc
// invocation so the resulting binary writes .gcda files when run, and
// .gcno files sit next to the .o. Pairs with `make ci-coverage` and
// the gcov-driven report under build/coverage/. The flag also forces
// the user-program build into -O0 -g (matching the COV_FLAGS pattern
// in the Makefile) so gcov line numbers don't get scrambled by
// optimisation.
static bool g_coverage = false;

// --profile: -O2 with frame pointers and debug info, for `perf record -g`
// and friends.
//
// --quick already gives -O0 -g, but -O0 is the wrong tool for a profile:
// it inlines nothing and keeps every temporary live, so the hot spots it
// reports are not the ones the shipped -O2 binary has. And the default
// -O2 build carries no DWARF and omits frame pointers, so a sampling
// profiler cannot unwind it — measured on the std.http.server.lb
// benchmark, gdb resolved 239 of 240 sampled frames as `??`.
//
// The combination a profiler actually needs is -O2 (same code as ships)
// plus -g (symbols) plus -fno-omit-frame-pointer (unwindable). None of
// the existing modes give all three, so profiling meant emitting the C
// with aetherc and hand-compiling it.
static bool g_profile = false;

// --size: -Oz plus strip-all and dead-code elimination, for a shipped
// artifact where bytes matter more than debuggability.
//
// The other three modes are all debug-oriented -- --quick is -O0 -g,
// --profile is -O2 -g -fno-omit-frame-pointer, --coverage is -O0 -g
// --coverage -- and the default -O2 sits in the middle. Nothing pointed
// the other way, so anyone shipping a library had to emit the C and
// hand-compile it, which is exactly the hand-rolled script this is meant
// to delete.
//
// It matters most on the cross path. `zig cc` emits DWARF by DEFAULT, even
// at -O2, and nothing in the cross backend passes -g0 -- so a
// cross-compiled --emit=lib artifact is overwhelmingly debug information.
// Measured on a two-function wasi library: 956,573 bytes, of which 97.4%
// is .debug*/name sections; code and data are the rest. The equivalent
// native .so has zero .debug* sections, so this is a cross-path problem
// rather than something every target suffers.
//
// Deliberately NOT the default. A 38x size difference is discoverable --
// anyone shipping to a browser will find the flag -- whereas stripping
// every build by default would make the first "why can't I get a stack
// trace from my wasm module" report genuinely hard to diagnose. Named
// modes keep the trade-off visible at the point of choosing it.
static bool g_size = false;

// Build an aetherc command string with optional --lib flag
/* #1882: when a cached build is in flight, ae points aetherc's --emit-deps at
 * a manifest of this build's own (cache_manifest_begin), which moves to the
 * source's stable depfile slot once the program is built, so the NEXT run can
 * key on it. Set by the build/run sites right before build_aetherc_cmd; empty
 * (skip) otherwise. */
static char g_emit_deps_path[1300] = "";

/* The key to store the program under, asked once aetherc has written this
 * build's manifest: 0 when there is none, or when a file changed after
 * aetherc read it (#4269). */
static unsigned long long cache_store_key(const char* file, const char* extra_files,
                                          const char* opt_level, const char* salt) {
    unsigned long long k = compute_cache_key(file, extra_files, opt_level, salt);
    return k != 0 && cache_manifest_is_current() ? k : 0;
}

/* Once the program is linked: whether `key` still names what it was built
 * from. The C compiler reads the extra C files, a module's @source files and
 * their headers after the key was made; one edited in between is in the
 * program and not in the key, and the program was then handed out again when
 * the file went back to what it had been (#4269). Also ends the manifest's
 * part in this build: it moves to the source's slot. */
static bool cache_store_key_holds(unsigned long long key, const char* file,
                                  const char* extra_files, const char* opt_level,
                                  const char* salt) {
    bool holds = key != 0 && compute_cache_key(file, extra_files, opt_level, salt) == key;
    if (key != 0 && !holds && tc.verbose)
        fprintf(stderr, "[cache] not stored: a file changed during the build\n");
    if (g_emit_deps_path[0]) cache_manifest_place();
    g_emit_deps_path[0] = '\0';
    return holds;
}

/* #2297: `ae build --emit=lib --package <pkg>`: the package being built as
 * one library, and the aetherc flag that says so. */
static char g_build_package[256] = "";
static char g_lib_package_flag[300] = "";
/* #4174: --units: how many units the generated C is compiled as, and the
 * flag that tells aetherc. */
static int g_units = 1;
static char g_units_flag[32] = "";
/* #4302: --jobs: the most C compiler processes that run at once, 0 for one a
 * processor. */
static int g_jobs = 0;

/* #2931: a namespace library's name, as the aetherc flag that passes it,
 * since its source is a generated file: it names the release a string one
 * of the library's exports returns goes back through. Any other library is
 * named by its package or entry file, the same on every target. */
static char g_lib_id_flag[300] = "";

static char* ae_path_printf(const char* fmt, ...);

/* #2297: the shared runtime's library: the import library on Windows, the
 * shared object elsewhere. */
static const char* ae_shared_runtime_file_name(void) {
#if defined(_WIN32)
    return "libaether.dll.a";
#elif defined(__APPLE__)
    return "libaether.dylib";
#else
    return "libaether.so";
#endif
}

static int ae_src_shared_runtime_dir(char* dir, size_t dcap);   /* #4159 */

/* #2297: the shared runtime's directory, `<lib dir>/shared`, into `dir`
 * (which holds a tc.lib path and 8 bytes more). Returns 0 when the
 * toolchain has no shared runtime there.
 *
 * #4159: when this build compiles the runtime from source (a compiler on
 * another C runtime, --trace), the shared runtime is the one built from
 * that source for this compiler, in the build cache
 * (ae_build_src_shared_runtime): the toolchain's is libaether.a linked
 * whole, refused for the same reason the archive is. */
static int ae_shared_runtime(char* dir, size_t dcap) {
    if (ae_runtime_from_source()) {
        if (!ae_src_shared_runtime_dir(dir, dcap)) return 0;
        char* file = ae_path_printf("%s/%s", dir, ae_shared_runtime_file_name());
        int found = file && path_exists(file);
        free(file);
        return found;
    }
    if (!tc.has_lib) return 0;
    char lib_dir[sizeof(tc.lib)];
    snprintf(lib_dir, sizeof(lib_dir), "%s", tc.lib);
    char* slash = strrchr(lib_dir, '/');
    char* bslash = strrchr(lib_dir, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (slash) *slash = '\0';
    snprintf(dir, dcap, "%s/shared", lib_dir);
    char* file = ae_path_printf("%s/%s", dir, ae_shared_runtime_file_name());
    int found = path_exists(file);
    free(file);
    return found;
}

/* The -laether a link line carries: the static archive, or the shared
 * runtime under --shared-runtime: its library by full path and, off
 * Windows, its directory as the rpath. By full path, never -laether: the
 * static archive's directory is first on -L and a -laether would find
 * libaether.a there. Built whole, whatever the length of the install path
 * (#2862: a fixed 1400 bytes cut a long one into a broken link argument).
 * NULL (with the reason printed) when the shared runtime was asked for and
 * this toolchain has none. */
static const char* ae_runtime_link_arg(void) {
    if (!g_shared_runtime) return "-laether";
    static char* arg = NULL;
    /* <lib dir> + "/shared": the directory the shared runtime is looked for in. */
    char dir[sizeof(tc.lib) + 8] = "";
    if (!ae_shared_runtime(dir, sizeof(dir))) {
        fprintf(stderr,
            "Error: --shared-runtime: this toolchain has no shared runtime (looked in %s).\n"
            "       Build it with `make shared-runtime`, or install a release that ships it.\n",
            dir[0] ? dir : "<lib>/shared");
        return NULL;
    }
    free(arg);
#if defined(_WIN32)
    arg = ae_path_printf("\"%s/%s\"", dir, ae_shared_runtime_file_name());
#else
    arg = ae_path_printf("\"%s/%s\" -Wl,-rpath,%s", dir, ae_shared_runtime_file_name(), dir);
#endif
    return arg;
}

static void cmd_too_long(char* cmd, size_t size, int needed);

void build_aetherc_cmd(char* cmd, size_t cmd_size, const char* input, const char* output) {
    const char* emit_flag = "";
    if (g_emit_csrc)                   emit_flag = " --emit=csrc";
    else if (g_emit_obj)               emit_flag = " --emit=lib";
    else if (g_emit_lib && g_emit_exe) emit_flag = " --emit=both";
    else if (g_emit_lib)               emit_flag = " --emit=lib";
    // exe-only is the default; no flag needed.

    /* #996 --emit=csrc: also emit the catalog header (.h) and the machine-
     * readable JSON catalog (.catalog.json) alongside the .c. The header path
     * is the .c output with .c → .h (or +.h if no .c suffix); the JSON path
     * strips a trailing .c and appends .catalog.json. */
    char csrc_hdr_flag[PATH_MAX + 32] = "";
    char csrc_json_flag[PATH_MAX + 40] = "";
    /* A wasm --emit=lib needs the catalog too, not just --emit=csrc: it is
     * where the export set comes from when the caller gives no --export=
     * flags, and it is where the aether_ mangling is already resolved. */
    if ((g_emit_csrc || g_wasm_lib_wants_catalog) && output) {
        char hpath[PATH_MAX];
        snprintf(hpath, sizeof(hpath), "%s", output);
        size_t hl = strlen(hpath);
        if (hl > 2 && hpath[hl-2] == '.' && hpath[hl-1] == 'c') {
            hpath[hl-1] = 'h';
        } else {
            snprintf(hpath + hl, sizeof(hpath) - hl, ".h");
        }
        snprintf(csrc_hdr_flag, sizeof(csrc_hdr_flag),
                 " --emit-catalog-header=%s", hpath);

        char jpath[PATH_MAX];
        snprintf(jpath, sizeof(jpath), "%s", output);
        size_t jl = strlen(jpath);
        if (jl > 2 && jpath[jl-2] == '.' && jpath[jl-1] == 'c') jpath[jl-2] = '\0';
        size_t jb = strlen(jpath);
        snprintf(jpath + jb, sizeof(jpath) - jb, ".catalog.json");
        snprintf(csrc_json_flag, sizeof(csrc_json_flag),
                 " --emit-catalog-json=%s", jpath);
    }

    // --with= is forwarded verbatim to aetherc, which owns parsing and
    // the reject messages. Only attached when non-empty so exe builds
    // don't see a spurious flag.
    char with_flag[256] = "";
    if (g_with_caps[0]) {
        snprintf(with_flag, sizeof(with_flag), " --with=%s", g_with_caps);
    }
    /* The modules ae generated for binary imports bind another library's
     * exports with externs; aetherc's --emit=lib extern gate trusts those
     * directories, and only because ae names them here. */
    char* stub_flags = ae_binimport_stub_flags();
    /* A cross build tells aetherc what it is building for, so a `when
     * target.os / target.arch` arm is chosen for the target, not the host. */
    const char* t_os = NULL;
    const char* t_arch = NULL;
    if (cross_target_os_arch(g_build_target, &t_os, &t_arch)) {
        size_t wl = strlen(with_flag);
        snprintf(with_flag + wl, sizeof(with_flag) - wl,
                 " --target-os=%s --target-arch=%s --target-platform=%s", t_os, t_arch,
                 cross_target_platform(g_build_target));
    }

    /* Emit one `--lib <dir>` per entry rather than a single
     * `--lib "a:b:c"` separator-string. Each arg is therefore a
     * plain directory path — survives cmd.exe, MSYS2, and any
     * other shell quoting without depending on `;` or `:`
     * preservation inside double quotes. Issue #413. */
    char* lib_flags = tc_lib_flags();
    char deps_flag[1340] = "";
    if (g_emit_deps_path[0]) {
        snprintf(deps_flag, sizeof(deps_flag), " --emit-deps=%s", g_emit_deps_path);
    }

    /* The catalog of a library linked against the shared runtime says so,
     * and a program importing it follows (#2297). */
    const char* shared_rt_flag = (g_shared_runtime && g_emit_lib) ? " --shared-runtime" : "";
    /* --emit=obj with --export: the object's linkage is decided when the C is
     * generated (there is no link step to apply an export list): the named
     * functions keep external linkage, everything else is static, so any
     * number of such objects link into one program side by side. */
    char obj_exports_flag[8256] = "";
    if (g_emit_obj && g_export_count > 0) {
        snprintf(obj_exports_flag, sizeof(obj_exports_flag), " --obj-exports=%s", g_wasm_exports);
    }
    const char* lib_actors_flag = g_binimport_actors ? " --lib-actors" : "";
    int w = snprintf(cmd, cmd_size, "\"%s\"%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s \"%s\" \"%s\"",
                     tc.compiler, g_units_flag, emit_flag, obj_exports_flag, csrc_hdr_flag, csrc_json_flag, with_flag, stub_flags,
                     g_lib_package_flag, g_lib_id_flag, shared_rt_flag,
                     lib_actors_flag, defines_flags(), lib_flags, deps_flag,
                     report_flags(), input, output);
    free(lib_flags);
    free(stub_flags);
    if (w >= (int)cmd_size) cmd_too_long(cmd, cmd_size, w);
}

// --------------------------------------------------------------------------
// Utility functions
// --------------------------------------------------------------------------

/* Splits a command string into an argument vector for a spawn. There is no
 * shell, so this tokenizer IS the quoting rule: a space separates
 * arguments, and a double quote anywhere in a token opens or closes a
 * quoted run, in which spaces are kept, and is itself removed. Anywhere,
 * not only at a token's start: the flags built here include
 * `-I"/path/with space"` and `-L"..."`, and passing `-I"/path"` with its
 * quotes made the C compiler look for a directory of that literal name
 * (#1986).
 *
 * The vector and its strings are one allocation, released with free(), and
 * neither the number nor the length of the arguments is bounded: the fixed
 * table of 511 this replaced dropped the rest of a longer command without
 * a word (#2534). NULL when out of memory. */
static char** ae_split_command(const char* cmd, int* count) {
    int n = 0;
    for (const char* p = cmd; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        n++;
        int in_quotes = 0;
        while (*p && (in_quotes || *p != ' ')) {
            if (*p == '"') in_quotes = !in_quotes;
            p++;
        }
    }
    /* An argument's characters are its source characters less its quotes,
     * and its terminator takes the place of the space after it, or of the
     * end of the string: the strings fit in strlen(cmd) + 1. */
    size_t vec = ((size_t)n + 1) * sizeof(char*);
    char** argv = malloc(vec + strlen(cmd) + 1);
    if (!argv) return NULL;
    char* w = (char*)argv + vec;
    int i = 0;
    for (const char* p = cmd; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[i++] = w;
        int in_quotes = 0;
        while (*p && (in_quotes || *p != ' ')) {
            if (*p == '"') { in_quotes = !in_quotes; p++; continue; }
            *w++ = *p++;
        }
        *w++ = '\0';
    }
    argv[i] = NULL;
    if (count) *count = i;
    return argv;
}

static void print_argv(char* const* argv) {
    fputs("[cmd]", stderr);
    for (int i = 0; argv[i]; i++) fprintf(stderr, " %s", argv[i]);
    fputc('\n', stderr);
}

static int ae_spawn(char* const* argv, int quiet, const char* capture, int forward);

/* Runs a command string: split by ae_split_command, then spawned.
 * quiet=0: show all output, 1: hide stdout and stderr, 2: hide stdout only
 * (keep stderr for warnings), 3: stdout to the file `capture`, 4: stdout and
 * stderr both to the file `capture` (a compiler's diagnostics, to read). */
static int run_command(const char* cmd_str, int quiet, const char* capture) {
    if (tc.verbose) fprintf(stderr, "[cmd] %s\n", cmd_str);
    char** argv = ae_split_command(cmd_str, NULL);
    if (!argv) {
        fprintf(stderr, "error: out of memory splitting a command\n");
        return AE_SPAWN_FAILED;
    }
    int rc = argv[0] ? ae_spawn(argv, quiet, capture, 0) : 0;
    free(argv);
    return rc;
}

#ifndef _WIN32
/* The pid of the program `ae run` launched, for the signal forwarder.
 * volatile sig_atomic_t because the handler reads it. 0 = nothing running. */
static volatile sig_atomic_t g_child_pid = 0;

/* Forward a terminating signal to the child, then re-raise it so `ae`
 * dies of the same signal it was sent (correct $? for the shell).
 *
 * WHY THIS EXISTS: `ae run` builds, then SPAWNS the built binary and
 * waits — it does not exec it, because it still has work to do afterwards
 * (evict a crashed binary from the cache, delete a non-cached temp exe).
 * That means `ae run server.ae & ; kill $!` killed only the wrapper and
 * ORPHANED the server, which kept its listening socket. On an ephemeral
 * CI runner nobody notices; on a persistent box the orphan squats the
 * port and the NEXT run of the same test fails to bind — a green run
 * poisoning the one after it, with no code change in between.
 *
 * Forwarding rather than exec'ing keeps the post-run cleanup intact. */
static void forward_signal_to_child(int sig) {
    if (g_child_pid > 0) kill((pid_t)g_child_pid, sig);
    /* Restore the default and re-raise so we report death-by-signal
     * rather than exiting 0 out of a handler. */
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Spawns argv[0], looked up on PATH, with `argv` through posix_spawnp
 * (no /bin/sh in between) and waits for it. `quiet` and `capture` as for
 * run_command. `forward` relays SIGTERM, SIGINT and SIGHUP to the child
 * while it runs: only for the program `ae run` launches, never for a build
 * step. Returns the exit status, the negated signal for a child killed by
 * one, or AE_SPAWN_FAILED, with the reason printed, when it never
 * started. */
static int ae_spawn(char* const* argv, int quiet, const char* capture, int forward) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (quiet == 1) {
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    } else if (quiet == 2) {
        // Hide stdout but keep stderr (so gcc warnings are visible)
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    } else if ((quiet == 3 || quiet == 4) && capture) {
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, capture,
                                         O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (quiet == 4) posix_spawn_file_actions_adddup2(&fa, STDOUT_FILENO, STDERR_FILENO);
    }

    pid_t pid;
    int ret = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (ret != 0) {
        /* posix_spawnp reports the reason as its return value. Printed here
         * because this is the only place that has it, and a build that ends
         * with "could not be started: Resource temporarily unavailable" is
         * diagnosable where a bare failure is not. */
        fprintf(stderr, "error: could not start '%s': %s\n", argv[0], strerror(ret));
        return AE_SPAWN_FAILED;
    }

    /* Install forwarders only while the child is alive, and keep the
     * previous dispositions so `ae` is unchanged for every other path. */
    struct sigaction old_term, old_int, old_hup;
    if (forward) {
        g_child_pid = (sig_atomic_t)pid;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = forward_signal_to_child;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, &old_term);
        sigaction(SIGINT,  &sa, &old_int);
        sigaction(SIGHUP,  &sa, &old_hup);
    }

    int status = 0;
    /* EINTR: a forwarded signal interrupts waitpid; resume rather than
     * abandoning the child (which would orphan it — the very bug). */
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }

    if (forward) {
        sigaction(SIGTERM, &old_term, NULL);
        sigaction(SIGINT,  &old_int,  NULL);
        sigaction(SIGHUP,  &old_hup,  NULL);
        g_child_pid = 0;
    }

    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return -WTERMSIG(status);  // negative signal number
    return -1;
}
#endif

// Windows: use _spawnvp to avoid cmd.exe quoting issues with system()
#ifdef _WIN32
#include <process.h>
#include <io.h>
#include <fcntl.h>     // _O_CREAT / _O_TRUNC for the stdout capture
#include <sys/stat.h>  // _S_IREAD / _S_IWRITE for the file it creates
#ifndef _O_WRONLY
#define _O_WRONLY 1
#endif
/* `_O_BINARY` is in MinGW's <fcntl.h> but some compile-flag combos
 * (-D__STRICT_ANSI__, `-std=c11` without `_DEFAULT_SOURCE`, certain
 * MSYS2 mingw-w64 builds) gate it behind underscore-prefix macros
 * that aren't defined. Fall back to the literal MSVCRT value so the
 * `_setmode(_fileno(stdout), _O_BINARY)` LF-only output dance for
 * `ae lib-path` (#413 Windows follow-up) is portable across the
 * matrix. Same workaround pattern this section already uses for
 * `_O_WRONLY` above. */
#ifndef _O_BINARY
#define _O_BINARY 0x8000
#endif
/* Same gate, same fallback, for the flags the stdout capture creates its file
 * with. The cross-build leg failed on exactly this: <fcntl.h> is included
 * above, and _O_CREAT still was not visible. */
#ifndef _O_CREAT
#define _O_CREAT 0x0100
#endif
#ifndef _O_TRUNC
#define _O_TRUNC 0x0200
#endif
#ifndef _S_IREAD
#define _S_IREAD 0x0100
#endif
#ifndef _S_IWRITE
#define _S_IWRITE 0x0080
#endif
/* #2533: does `prog`, spawned as _spawnvp will spawn it, run as a batch
 * file? Windows runs a .cmd/.bat through cmd.exe, whose command line is
 * capped at 8191 characters, where an .exe takes 32 KB. The resolution
 * mirrors the CRT's: a name with a directory part is tried as is; a bare
 * name is looked for in the current directory and then in each PATH entry;
 * a name without an extension is tried with .com, .exe, .bat and .cmd in
 * that order. 1 when the file that will run has a .cmd or .bat extension, 0
 * when it has not, -1 when there is no such file (win_find_prog). */
#define AE_WIN_PATH_MAX 4096

static int win_name_has_batch_ext(const char* name) {
    size_t n = strlen(name);
    if (n < 4) return 0;
    const char* ext = name + n - 4;
    return _stricmp(ext, ".cmd") == 0 || _stricmp(ext, ".bat") == 0;
}

static int win_file_exists(const char* path) {
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* The file `dir\name[ext]` that the CRT would run, with `ext` tried in its
 * order when `name` has no extension of its own; its batch-ness, or -1 when
 * nothing is found there. */
static int win_resolve_in_dir(const char* dir, const char* name) {
    char path[AE_WIN_PATH_MAX];
    const char* base = strrchr(name, '\\');
    const char* base2 = strrchr(name, '/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : name;
    int has_ext = strchr(base, '.') != NULL;
    if (dir && *dir) snprintf(path, sizeof(path), "%s\\%s", dir, name);
    else snprintf(path, sizeof(path), "%s", name);
    if (has_ext) return win_file_exists(path) ? win_name_has_batch_ext(path) : -1;
    static const char* const exts[] = { ".com", ".exe", ".bat", ".cmd" };
    size_t len = strlen(path);
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        snprintf(path + len, sizeof(path) - len, "%s", exts[i]);
        if (win_file_exists(path)) return win_name_has_batch_ext(path);
    }
    return -1;
}

static int win_find_prog(const char* prog) {
    if (!prog || !*prog) return -1;
    if (strchr(prog, '\\') || strchr(prog, '/') || (prog[1] == ':')) {
        return win_resolve_in_dir(NULL, prog);
    }
    int r = win_resolve_in_dir(NULL, prog);
    if (r >= 0) return r;
    const char* path = getenv("PATH");
    if (!path) return -1;
    const char* p = path;
    while (*p) {
        const char* end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 0 && len < AE_WIN_PATH_MAX) {
            char dir[AE_WIN_PATH_MAX];
            memcpy(dir, p, len);
            dir[len] = '\0';
            if (dir[0] == '"' && len >= 2 && dir[len - 1] == '"') {
                memmove(dir, dir + 1, len - 2);
                dir[len - 2] = '\0';
            }
            r = win_resolve_in_dir(dir, prog);
            if (r >= 0) return r;
        }
        if (!end) break;
        p = end + 1;
    }
    return -1;
}

static int win_prog_is_batch(const char* prog) { return win_find_prog(prog) > 0; }

/* #2533: writes argv[1..] to a response file the way gcc's and clang's
 * `@file` reader takes it: one argument per line, in double quotes (so
 * spaces survive), with each backslash and quote escaped (a backslash is
 * the escape character there). The file's path goes to `out`; 0 when it
 * could not be written. */
static int win_write_response_file(char* const* argv, char* out, size_t out_size) {
    static int seq = 0;
    char name[64];
    snprintf(name, sizeof(name), "args_%d.rsp", seq++);
    if (!ae_private_temp_path(out, out_size, name)) return 0;   /* #3745 */
    FILE* f = fopen(out, "wb");
    if (!f) return 0;
    for (int i = 1; argv[i]; i++) {
        fputc('"', f);
        for (const char* p = argv[i]; *p; p++) {
            if (*p == '\\' || *p == '"') fputc('\\', f);
            fputc(*p, f);
        }
        fputs("\"\n", f);
    }
    int ok = !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (!ok) remove(out);
    return ok;
}

/* Whether an argument needs quotes on a Windows command line: the child's
 * C runtime splits at spaces and tabs and reads quotes as syntax, and a
 * batch file runs through cmd.exe, which takes & | < > ^ ( ) outside quotes
 * as its own. An empty argument needs them to exist at all. */
static int win_arg_needs_quotes(const char* arg) {
    return *arg == '\0' || strpbrk(arg, " \t\"&|<>^()") != NULL;
}

/* Writes `arg` at `w` as the child's C runtime reads it back out of the
 * command line (the rule the CRT and CommandLineToArgvW share) and returns
 * the end, at most 2 * strlen(arg) + 2 characters on. Bare when nothing in
 * it needs quotes; otherwise quoted, with a backslash before each quote of
 * its own and every run of backslashes doubled where a quote follows it,
 * its own or the closing one: 2n backslashes and a quote read back as n
 * backslashes and the quote's syntax, 2n + 1 as n and a literal quote. */
static char* win_quote_arg(const char* arg, char* w) {
    if (!win_arg_needs_quotes(arg)) {
        size_t len = strlen(arg);
        memcpy(w, arg, len);
        return w + len;
    }
    *w++ = '"';
    for (const char* p = arg; ; p++) {
        size_t bs = 0;
        while (*p == '\\') { bs++; p++; }
        if (*p == '\0') {
            for (size_t i = 0; i < 2 * bs; i++) *w++ = '\\';
            break;
        }
        size_t run = *p == '"' ? 2 * bs + 1 : bs;
        for (size_t i = 0; i < run; i++) *w++ = '\\';
        *w++ = *p;
    }
    *w++ = '"';
    return w;
}

/* cmd.exe refuses a longer line; kept under its 8191 with room for the
 * batch file's own expansion of %* and its path. */
#define WIN_CMD_LINE_MAX 8000

/* Spawns the program `ae run` launches (`forward` in ae_spawn) and waits for
 * it, as _spawnvp(_P_WAIT) would, with the program in a job object that kills
 * it when the job's last handle closes. ae holds that handle, so whatever
 * ends ae (Ctrl-C, TerminateProcess from a supervisor or a test harness) ends
 * the program with it: the Windows side of the POSIX signal forwarder, and
 * for the same reason. A program left behind keeps its listening socket, and
 * the next run of the same test cannot bind. When the program exits by
 * itself the kill is disarmed first, so anything it started and meant to
 * leave running stays. Where a job cannot be had (a parent job that refuses
 * nesting), the program runs as before. Returns what _spawnvp(_P_WAIT) would:
 * the exit status, or -1 with errno set when it never started. */
static int win_spawn_run_child(const char* prog, char* const* list) {
    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
            CloseHandle(job);
            job = NULL;
        }
    }
    intptr_t h = _spawnvp(_P_NOWAIT, prog, (const char* const*)list);
    if (h == -1) {
        int e = errno;
        if (job) CloseHandle(job);
        errno = e;
        return -1;
    }
    HANDLE child = (HANDLE)h;
    if (job && !AssignProcessToJobObject(job, child)) {
        CloseHandle(job);
        job = NULL;
    }
    DWORD code = (DWORD)-1;
    WaitForSingleObject(child, INFINITE);
    GetExitCodeProcess(child, &code);
    CloseHandle(child);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        CloseHandle(job);
    }
    errno = 0;
    return (int)code;
}

/* Spawns argv[0] with `argv` through _spawnvp and waits for it. `quiet`
 * and `capture` as for run_command; `forward` marks the program `ae run`
 * launches, which goes through win_spawn_run_child, as Windows has no
 * terminating signal to relay. Returns the exit status (for a crash, the
 * NTSTATUS the OS ended it with, negative as an int), or AE_SPAWN_FAILED,
 * with the reason printed, when it never started.
 *
 * _spawnvp joins its arguments with single spaces and quotes none of them,
 * so each goes in already quoted for the child's C runtime, the program's
 * own path included: a batch file runs through cmd.exe, which splits an
 * unquoted path at its spaces. The bare path is what _spawnvp looks up. */
static int ae_spawn(char* const* argv, int quiet, const char* capture, int forward) {
    int n = 0;
    size_t room = 0;
    for (; argv[n]; n++) room += 2 * strlen(argv[n]) + 3;
    if (n == 0) return 0;
    size_t vec = ((size_t)n + 1) * sizeof(char*);
    char** list = malloc(vec + room);
    if (!list) {
        fprintf(stderr, "error: could not start '%s': out of memory\n", argv[0]);
        return AE_SPAWN_FAILED;
    }
    char* w = (char*)list + vec;
    size_t line = 0;
    for (int i = 0; i < n; i++) {
        list[i] = w;
        w = win_quote_arg(argv[i], w);
        line += (size_t)(w - list[i]) + 1;
        *w++ = '\0';
    }
    list[n] = NULL;

    /* #2533: a batch file (a gcc.cmd wrapper or shim found on PATH) runs
     * through cmd.exe, whose command line is capped at 8191 characters: a
     * build from a deep directory failed with "The command line is too
     * long". Past the cap the arguments go through a response file,
     * `prog @file`, which gcc and clang read; an executable keeps the
     * direct spawn, whose own limit is 32 KB. */
    char rsp_path[AE_WIN_PATH_MAX];
    rsp_path[0] = '\0';
    char rsp_arg[AE_WIN_PATH_MAX + 1];
    char rsp_quoted[2 * (AE_WIN_PATH_MAX + 1) + 3];
    char* rsp_list[3];
    char* const* spawn_list = list;
    if (line > WIN_CMD_LINE_MAX && n > 1 && win_prog_is_batch(argv[0]) &&
        win_write_response_file(argv, rsp_path, sizeof(rsp_path))) {
        snprintf(rsp_arg, sizeof(rsp_arg), "@%s", rsp_path);
        *win_quote_arg(rsp_arg, rsp_quoted) = '\0';
        rsp_list[0] = list[0];
        rsp_list[1] = rsp_quoted;
        rsp_list[2] = NULL;
        spawn_list = rsp_list;
        if (tc.verbose) fprintf(stderr, "[cmd] arguments in %s\n", rsp_path);
    }

    // Redirect stdout/stderr for quiet modes
    int saved_stdout = -1, saved_stderr = -1;
    if (quiet == 1 || quiet == 2) {
        fflush(stdout);
        saved_stdout = _dup(1);
        int nul = _open("nul", _O_WRONLY);
        if (nul >= 0) { _dup2(nul, 1); _close(nul); }
    }
    if ((quiet == 3 || quiet == 4) && capture) {
        fflush(stdout);
        saved_stdout = _dup(1);
        int fd = _open(capture, _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
        if (fd >= 0) {
            _dup2(fd, 1);
            if (quiet == 4) {
                fflush(stderr);
                saved_stderr = _dup(2);
                _dup2(fd, 2);
            }
            _close(fd);
        }
    }
    if (quiet == 1) {
        fflush(stderr);
        saved_stderr = _dup(2);
        int nul = _open("nul", _O_WRONLY);
        if (nul >= 0) { _dup2(nul, 2); _close(nul); }
    }

    /* _spawnvp returns the child's exit status, or -1 with errno set when
     * the child never started. A child CAN exit 0xFFFFFFFF, so -1 alone does
     * not separate the two; errno, cleared first, does. */
    errno = 0;
    int ret = forward
        ? win_spawn_run_child(argv[0], spawn_list)
        : (int)_spawnvp(_P_WAIT, argv[0], (const char* const*)spawn_list);
    int spawn_errno = (ret == -1) ? errno : 0;
    if (rsp_path[0]) remove(rsp_path);
    free(list);

    // Restore
    if (saved_stdout >= 0) { _dup2(saved_stdout, 1); _close(saved_stdout); }
    if (saved_stderr >= 0) { _dup2(saved_stderr, 2); _close(saved_stderr); }

    /* After the handles are back, or the message would go to nul. */
    if (spawn_errno != 0) {
        fprintf(stderr, "error: could not start '%s': %s\n",
                argv[0], strerror(spawn_errno));
        return AE_SPAWN_FAILED;
    }
    return ret;
}

/* #3842: see the POSIX twin above run_cmd_capture_stdout_wait. A command
 * line long enough to need ae_spawn's response file is run whole. */
int run_cmd_capture_stdout_start(const char* cmd, const char* path, AeChild* child) {
    child->running = 0;
    if (!path || !path[0]) return 0;
    char** argv = ae_split_command(cmd, NULL);
    if (!argv || !argv[0]) {
        free(argv);
        return 0;
    }
    int n = 0;
    size_t room = 0;
    for (; argv[n]; n++) room += 2 * strlen(argv[n]) + 3;
    size_t vec = ((size_t)n + 1) * sizeof(char*);
    char** list = malloc(vec + room);
    if (!list) {
        free(argv);
        return 0;
    }
    char* w = (char*)list + vec;
    size_t line = 0;
    for (int i = 0; i < n; i++) {
        list[i] = w;
        w = win_quote_arg(argv[i], w);
        line += (size_t)(w - list[i]) + 1;
        *w++ = '\0';
    }
    list[n] = NULL;
    intptr_t h = -1;
    if (line <= WIN_CMD_LINE_MAX) {
        if (tc.verbose) fprintf(stderr, "[cmd] %s\n", cmd);
        fflush(stdout);
        int saved_stdout = _dup(1);
        int fd = _open(path, _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
        if (saved_stdout >= 0 && fd >= 0) {
            _dup2(fd, 1);
            h = _spawnvp(_P_NOWAIT, argv[0], (const char* const*)list);
            _dup2(saved_stdout, 1);
        }
        if (fd >= 0) _close(fd);
        if (saved_stdout >= 0) _close(saved_stdout);
    }
    free(list);
    free(argv);
    if (h == -1) return 0;
    child->handle = (long long)h;
    child->running = 1;
    return 1;
}

int run_cmd_capture_stdout_wait(AeChild* child) {
    if (!child->running) return AE_SPAWN_FAILED;
    child->running = 0;
    HANDLE p = (HANDLE)(intptr_t)child->handle;
    DWORD code = (DWORD)-1;
    /* A wait or an exit code that cannot be had is no answer: the probe
     * asks again, as on POSIX. */
    int ok = WaitForSingleObject(p, INFINITE) == WAIT_OBJECT_0 && GetExitCodeProcess(p, &code);
    CloseHandle(p);
    return ok ? (int)code : AE_SPAWN_FAILED;
}
#endif

int run_cmd(const char* cmd) {
    return run_command(cmd, 0, NULL);
}

// Run a command, suppressing all output (quiet mode)
int run_cmd_quiet(const char* cmd) {
    return run_command(cmd, 1, NULL);
}

/* The shared-library extension for a build TARGET -- not the host. (#1648)
 *
 * NULL or "native" answers for the host. A cross target is classified by its
 * CANONICAL triple from cross_target_to_zig -- the same mapping the build
 * itself links with -- so an alias (`arm64-macos`, `amd64-linux`) cannot be
 * named one way and linked another. `wasm` (the Emscripten target) has no zig
 * triple and is its own case. Everything else is an ELF platform. */
static const char* shared_lib_ext_for(const char* target) {
    if (!target || strcmp(target, "native") == 0) {
#ifdef __APPLE__
        return ".dylib";
#elif defined(_WIN32)
        return ".dll";
#else
        return ".so";
#endif
    }
    const char* z = cross_target_to_zig(target);
    const char* t = z ? z : target;
    if (strstr(t, "windows")) return ".dll";
    if (cross_target_is_apple(t)) return ".dylib";
    if (strstr(t, "wasm"))    return ".wasm";
    return ".so";
}

/* The executable extension for a build TARGET: `.exe` for Windows, nothing
 * anywhere else. EXE_EXT is the HOST's, and a Linux binary cross-built on
 * Windows used to come out named `app.exe` from it. */
static const char* exe_ext_for(const char* target) {
    if (!target || strcmp(target, "native") == 0) return EXE_EXT;
    const char* z = cross_target_to_zig(target);
    const char* t = z ? z : target;
    return strstr(t, "windows") ? ".exe" : "";
}

/* Say when the compile step did not exit normally.
 *
 * A compiler that rejects the program exits 1 and has already explained
 * itself; repeating "exit status 1" under its diagnostics is noise. A
 * compiler that is KILLED explains nothing, and "Compilation failed." was
 * then the whole report -- not enough to tell a rejected program from a
 * process the OS took away, which is the difference between a bug in the
 * code and a machine under memory pressure. A sweep run hit exactly that
 * and left nothing to diagnose.
 *
 * `ae_spawn` returns -signal for a child that died of one, and on Windows
 * an abnormal termination carries an NTSTATUS whose high bit is set, so
 * both land as a negative rc. That, and only that, is worth a note here.
 *
 * Returns a string to append to the failure line, "" for an ordinary
 * non-zero exit. `buf` holds AE_EXIT_NOTE_MAX bytes, the longest note
 * whole (#2862: the Windows one, 100 bytes, was cut to the 95 of a
 * 96-byte buffer). */
#define AE_EXIT_NOTE_MAX 128
static const char* exit_status_note(char* buf, size_t size, int rc) {
    buf[0] = '\0';
    if (rc == AE_SPAWN_FAILED) {
        snprintf(buf, size, " (it could not be started -- see the error above; "
                            "nothing was compiled)");
        return buf;
    }
    if (rc >= 0) return buf;
#ifndef _WIN32
    snprintf(buf, size, " (killed by signal %d -- it printed no diagnostic "
                        "because it never reached one)", -rc);
#else
    snprintf(buf, size, " (terminated abnormally, status 0x%08X -- it printed "
                        "no diagnostic because it never reached one)",
             (unsigned)rc);
#endif
    return buf;
}

/* Where a compile step's stdout is parked so a failure can print it: this
 * process's private temp directory (#3745). "" when it cannot be made, and
 * run_cmd_capture_stdout then hides stdout instead of capturing it. */
static const char* compile_log_path(char* buf, size_t size) {
    ae_private_temp_path(buf, size, "build.out");
    return buf;
}

/* Run a command with stderr passing through and stdout captured to `path`.
 *
 * The compile steps hide stdout so a successful build is quiet, and on failure
 * the driver used to re-run the ENTIRE compile just to show what was hidden:
 * a second compile of the same file, and every stderr diagnostic printed
 * twice. Capturing instead costs one temp file, and the caller prints it only
 * when the command fails. Dropping stdout outright is not an option, since a
 * C compiler that reports through it (emcc does) would fail with no
 * explanation at all. */
int run_cmd_capture_stdout(const char* cmd, const char* path) {
    if (!path || !path[0]) return run_command(cmd, 2, NULL);   /* nowhere to capture to */
    return run_command(cmd, 3, path);
}

/* Both stdout and stderr of `cmd` into the file `path`, for a caller that
 * reads the diagnostics before deciding what to say (#3806). */
int run_cmd_capture_all(const char* cmd, const char* path) {
    if (!path || !path[0]) return run_command(cmd, 0, NULL);
    return run_command(cmd, 4, path);
}

/* #3842: run_cmd_capture_stdout without the wait, and the wait. The child
 * is spawned exactly as ae_spawn spawns it (quiet 3), only not waited for:
 * ae goes on with other work, and the status comes from _wait. A command
 * that cannot be started this way is reported as not started, and the
 * caller runs it whole, which says why it failed if it does. */
#ifndef _WIN32
int run_cmd_capture_stdout_start(const char* cmd, const char* path, AeChild* child) {
    child->running = 0;
    if (!path || !path[0]) return 0;
    char** argv = ae_split_command(cmd, NULL);
    if (!argv || !argv[0]) {
        free(argv);
        return 0;
    }
    if (tc.verbose) fprintf(stderr, "[cmd] %s\n", cmd);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    pid_t pid;
    int ret = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    free(argv);
    if (ret != 0) return 0;
    child->handle = (long long)pid;
    child->running = 1;
    return 1;
}

/* A child another wait reaped before its own wait came (ae_run_parallel's
 * waitpid(-1) can reap the overlapped `--version` run, #3842): its status,
 * kept for that wait. One such child at a time is all ae starts; a full
 * table leaves the child's own wait to fail, which is safe. */
static struct { pid_t pid; int status; } s_reaped_early[4];
static int s_reaped_early_n;

static void child_reaped_early(pid_t pid, int status) {
    if (s_reaped_early_n < (int)(sizeof(s_reaped_early) / sizeof(s_reaped_early[0]))) {
        s_reaped_early[s_reaped_early_n].pid = pid;
        s_reaped_early[s_reaped_early_n].status = status;
        s_reaped_early_n++;
    }
}

static int child_take_reaped(pid_t pid, int* status) {
    for (int i = 0; i < s_reaped_early_n; i++) {
        if (s_reaped_early[i].pid != pid) continue;
        *status = s_reaped_early[i].status;
        s_reaped_early[i] = s_reaped_early[--s_reaped_early_n];
        return 1;
    }
    return 0;
}

/* A wait that fails (ECHILD: the child was reaped elsewhere and its status
 * is gone) is AE_SPAWN_FAILED, never an answer: status 0 would read as an
 * exit 0, and the `--version` probe would take whatever its output file
 * holds for the compiler's answer. As AE_SPAWN_FAILED, the probe asks the
 * compiler again (#3707). */
int run_cmd_capture_stdout_wait(AeChild* child) {
    if (!child->running) return AE_SPAWN_FAILED;
    child->running = 0;
    pid_t pid = (pid_t)child->handle;
    int status = 0;
    if (!child_take_reaped(pid, &status)) {
        pid_t got;
        while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) { }
        if (got != pid) return AE_SPAWN_FAILED;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

/* Print a captured stdout log to stderr, so it interleaves with the
 * diagnostics that streamed through live. Silent when there is nothing. */
void dump_captured_stdout(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, stderr);
    fclose(f);
    fflush(stderr);
}

// Run a command, showing stderr (warnings) but hiding stdout
int run_cmd_show_warnings(const char* cmd) {
    return run_command(cmd, 2, NULL);
}

/* Say what a crashed child died of. run_argv_forwarding returns the negated
 * signal on POSIX; on Windows _spawnvp hands back the process exit code,
 * which for a crash is the NTSTATUS the OS terminated it with (0xC0000094
 * for an integer divide by zero, 0xC0000005 for an access violation) --
 * negative as an int, so the same `rc < 0` test catches both, and the
 * number is meaningless read as a signal. Both are named here. */
static void report_crash(int rc) {
#ifdef _WIN32
    unsigned code = (unsigned)rc;
    const char* what = NULL;
    switch (code) {
        case 0xC0000005u: what = "access violation"; break;
        case 0xC0000094u: what = "integer divide by zero"; break;
        case 0xC0000095u: what = "integer overflow"; break;
        case 0xC00000FDu: what = "stack overflow"; break;
        case 0xC0000374u: what = "heap corruption"; break;
        case 0xC0000409u: what = "stack buffer overrun"; break;
        case 0xC000001Du: what = "illegal instruction"; break;
        case 0xC000013Au: what = "interrupted (Ctrl-C)"; break;
        case 0xC0000008u: what = "invalid handle"; break;
        case 0x80000003u: what = "breakpoint"; break;
        default: break;
    }
    fprintf(stderr, "Program crashed (0x%08X", code);
    if (what) fprintf(stderr, ": %s", what);
    fprintf(stderr, ")\n");
#else
    fprintf(stderr, "Program crashed (signal %d", -rc);
    if (-rc == 11) fprintf(stderr, ": segmentation fault");
    else if (-rc == 6) fprintf(stderr, ": aborted");
    else if (-rc == 8) fprintf(stderr, ": floating point exception");
    else if (-rc == 7 || -rc == 10) fprintf(stderr, ": bus error");
    fprintf(stderr, ")\n");
#endif
}

/* Runs the program `ae run` launches, forwarding termination signals to
 * it. Build steps (aetherc, gcc) keep the plain run_cmd path, where
 * forwarding would be wrong. */
static int run_argv_forwarding(char* const* argv) {
    if (tc.verbose) print_argv(argv);
    return ae_spawn(argv, 0, NULL, 1);
}

/* AE_TEST_RUNNER — prefix the just-built binary with a runner program
 * instead of exec'ing it directly (#1592). Modelled on cargo's
 * CARGO_TARGET_<triple>_RUNNER=wine64: it keeps target-awareness at the
 * EDGE, so nothing downstream (std.spec, the test sources, the harnesses)
 * needs to know it is running under an emulator. The motivating use is
 * cross-testing Windows binaries under Wine on a Linux CI runner
 * (`AE_TEST_RUNNER=wine make test-ae`), but it is a general hook — any
 * wrapper works (qemu-user, a sudo shim, `time`, a tracing tool).
 *
 * Unset or empty means "exec directly", so every existing caller is
 * byte-for-byte unaffected. The value is emitted verbatim ahead of the
 * quoted exe path, so it may carry its own arguments
 * ("qemu-aarch64 -L /sysroot"); it is operator-supplied configuration,
 * exactly like CC, and is not sanitised beyond what run_cmd's tokenizer
 * already does.
 *
 * Returns "" (never NULL) when no runner is configured, so callers can
 * always splice it in unconditionally. */
static const char* test_runner_prefix(void) {
    const char* r = getenv("AE_TEST_RUNNER");
    if (!r) return "";
    while (*r == ' ' || *r == '\t') r++;   /* tolerate AE_TEST_RUNNER=" wine" */
    if (*r == '\0') return "";             /* set-but-empty == unset */
    return r;
}

// Validate that a path is safe for use in shell commands (no metacharacters)
static bool is_safe_path(const char* path) {
    if (!path) return false;
    for (const char* p = path; *p; p++) {
        // Reject shell metacharacters that could enable command injection
        if (*p == '`' || *p == '$' || *p == '|' || *p == ';' ||
            *p == '&' || *p == '\n' || *p == '\r' || *p == '\'' ||
            *p == '!' || *p == '(' || *p == ')') {
            return false;
        }
    }
    return true;
}

/* True when `path` names an existing regular file. Every caller probes
 * for a file (a compiler binary, a library, a source), and pairs this
 * with dir_exists where a directory is meant. The POSIX branch used
 * access(F_OK), which also succeeds for directories, so the same probe
 * answered differently per platform; both now mean "regular file". */
/* #1378 follow-up: both the include list and the MANIFEST source list were
 * fixed buffers that a long install prefix silently overflowed, dropping -I
 * entries and .c files from an otherwise correct build. They grow instead. */
/* printf into a new heap string sized to fit, for free(); NULL when out of
 * memory. For a piece of a command that holds user input of any length,
 * where a fixed buffer would cut it without a word (#2534). */
static char* ae_strdup_printf(const char* fmt, ...) {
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

/* A path (or a list of them) built with printf, of any length, in a string
 * the caller frees. Out of memory ends the run, as the --lib helpers do:
 * a path that could not be built would be taken for one that is absent
 * (#2543). */
static char* ae_path_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char* out = n < 0 ? NULL : (char*)malloc((size_t)n + 1);
    if (!out) {
        fprintf(stderr, "Error: out of memory building a path\n");
        exit(1);
    }
    va_start(ap, fmt);
    vsnprintf(out, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return out;
}

/* Append printf output to a string grown as needed (`*s` NULL to start). */
static void ae_path_appendf(char** s, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    size_t used = *s ? strlen(*s) : 0;
    char* grown = n < 0 ? NULL : (char*)realloc(*s, used + (size_t)n + 1);
    if (!grown) {
        fprintf(stderr, "Error: out of memory building a path\n");
        exit(1);
    }
    va_start(ap, fmt);
    vsnprintf(grown + used, (size_t)n + 1, fmt, ap);
    va_end(ap);
    *s = grown;
}

/* The working directory whole, a heap string for free(), or NULL when it
 * cannot be read. getcwd fills a buffer it fits in or fails with ERANGE,
 * so the buffer grows until it fits (#2888). */
static char* ae_getcwd_whole(void) {
    size_t cap = 256;
    for (;;) {
        char* buf = malloc(cap);
        if (!buf) return NULL;
        if (getcwd(buf, (int)cap)) return buf;
        free(buf);
        if (errno != ERANGE || cap >= ((size_t)1 << 20)) return NULL;
        cap *= 2;
    }
}

static int str_buf_grow(char** out, size_t* cap, size_t need_total) {
    if (need_total < *cap) return 1;
    size_t next = *cap ? *cap : 16384;
    while (next <= need_total) next *= 2;
    char* bigger = (char*)realloc(*out, next);
    if (!bigger) return 0;
    *out = bigger;
    *cap = next;
    return 1;
}

/* Build the source-fallback list from MANIFEST instead of a list kept by
 * hand. The hand-kept list had drifted to 13 of the 45 stdlib sources, so
 * a toolchain without libaether.a could not link most of std (missing
 * aether_alloc, aether_bytes, strbuilder, regex, worker and more).
 * MANIFEST is regenerated by every `make stdlib` and installed beside the
 * sources, so it cannot go stale. Returns 0 if it cannot be read, leaving
 * the caller's existing list in place. */
static int append_manifest_srcs(char** out, size_t* cap,
                                const char* manifest_path, const char* base) {
    FILE* mf = fopen(manifest_path, "r");
    if (!mf) return 0;
    if (!str_buf_grow(out, cap, 0)) { fclose(mf); return 0; }
    size_t pos = 0;
    (*out)[0] = '\0';
    char line[512];
    while (fgets(line, sizeof(line), mf)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        size_t n = strlen(p);
        while (n && (p[n-1] == '\n' || p[n-1] == '\r' || p[n-1] == ' ')) p[--n] = '\0';
        if (!n || *p == '#') continue;
        size_t need = strlen(base) + n + 5;
        if (!str_buf_grow(out, cap, pos + need)) { fclose(mf); return 0; }
        int w = snprintf(*out + pos, *cap - pos, "\"%s/%s\" ", base, p);
        if (w < 0 || (size_t)w >= *cap - pos) { fclose(mf); (*out)[0] = '\0'; return 0; }
        pos += (size_t)w;
    }
    fclose(mf);
    return pos > 0;
}


/* snprintf, with truncation reported rather than ignored.
 *
 * A path or a URL built by truncation names something other than what was
 * asked for. In a download-and-verify path that is worse than failing: a
 * shortened asset name fetches the wrong artifact, and a shortened checksum
 * URL turns a verified download into an unverified one. Callers check the
 * result and refuse rather than proceed under the wrong name.
 *
 * Returns 0 when the whole string fitted, -1 when it did not. */
static int ae_sprintf(char* buf, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return (n >= 0 && (size_t)n < cap) ? 0 : -1;
}

bool path_exists(const char* path) {
#ifdef _WIN32
    DWORD attrs = GetFileAttributesA(path);
    return (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

// Validate a string contains only safe characters for shell commands.
// Allows: alphanumeric, '.', '/', '-', '_', '@'
static bool is_safe_shell_arg(const char* s) {
    if (!s || !*s) return false;
    for (const char* p = s; *p; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '/' ||
            c == '-' || c == '_' || c == '@') continue;
        return false;
    }
    return true;
}

bool dir_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

void mkdirs(const char* path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char sep = *p;
            *p = '\0';
            mkdir_p(tmp);
            *p = sep;
        }
    }
    mkdir_p(tmp);
}

// Stream-copy src → dst, preserving the source file's permission bits
// so executables stay executable and libs stay non-executable. Returns
// 1 on success, 0 on any I/O failure. Rewrites dst in place: copy_file
// below is what callers use.
static int copy_file_in_place(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return 0;
    FILE* out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    char buf[8192];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    fclose(out);
#ifndef _WIN32
    if (ok) {
        struct stat src_st;
        if (stat(src, &src_st) == 0) {
            chmod(dst, src_st.st_mode & 07777);
        }
    }
#endif
    return ok;
}

#ifndef O_BINARY
#define O_BINARY 0
#endif

// src copied to dst as a new file: into a temporary beside dst, created
// exclusively, then renamed over it (#3801). Rewritten in place, a program
// that had run kept its inode with new bytes, and macOS killed the next run
// of it (SIGKILL, exit 137) though its bytes and signature were fine: the
// build cache materialises a cached binary over the previous one at every
// hit. Used for every file ae writes from another (a cached binary, a
// shared library, a DLL beside a program, a package's files), so none is
// rewritten under a reader. A symlinked destination is written through,
// as before, and where the rename cannot be made (a running program on
// Windows, a directory that takes no new file) the copy is made in place,
// which is what those cases did before. Returns 1 on success.
static int copy_file(const char* src, const char* dst) {
#ifndef _WIN32
    struct stat lst;
    if (lstat(dst, &lst) == 0 && S_ISLNK(lst.st_mode)) return copy_file_in_place(src, dst);
#else
    /* A symlink or junction destination (a reparse point): written through,
     * as on POSIX; MoveFileEx would replace the link itself. */
    DWORD dattr = GetFileAttributesA(dst);
    if (dattr != INVALID_FILE_ATTRIBUTES && (dattr & FILE_ATTRIBUTE_REPARSE_POINT))
        return copy_file_in_place(src, dst);
#endif
    size_t need = strlen(dst) + 48;
    char* tmp = (char*)malloc(need);
    if (!tmp) return copy_file_in_place(src, dst);
    static unsigned seq = 0;
    int fd = -1;
    for (int tries = 0; tries < 100 && fd < 0; tries++) {
        snprintf(tmp, need, "%s.ae-tmp-%ld-%u", dst, (long)getpid(), seq++);
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0700);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd >= 0) {
        /* Written through the descriptor the exclusive create gave, never
         * reopened by name: in a directory others may write, the name could
         * be made a symlink between the create and a reopen, and the copy
         * (and the mode) would land in the file it points at. */
        int ok = 1;
#ifndef _WIN32
        struct stat sst;
        if (stat(src, &sst) == 0 && fchmod(fd, sst.st_mode & 07777) != 0) ok = 0;
#endif
        FILE* out = ok ? fdopen(fd, "wb") : NULL;
        FILE* in = out ? fopen(src, "rb") : NULL;
        if (!out || !in) ok = 0;
        if (ok) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
                if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
            }
            if (ferror(in)) ok = 0;
        }
        if (in) fclose(in);
        if (out) {
            if (fclose(out) != 0) ok = 0;
        } else {
            close(fd);
        }
        if (ok && ae_replace_file(tmp, dst) == 0) {
            free(tmp);
            return 1;
        }
        remove(tmp);
    }
    free(tmp);
    return copy_file_in_place(src, dst);
}

static char* get_basename(const char* path) {
    const char* fslash = strrchr(path, '/');
    const char* bslash = strrchr(path, '\\');
    const char* base = (!fslash) ? bslash : (!bslash) ? fslash : (fslash > bslash ? fslash : bslash);
    if (!base) base = path; else base++;
    static char result[256];
    strncpy(result, base, sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    char* dot = strrchr(result, '.');
    if (dot) *dot = '\0';
    return result;
}

// Get directory containing this executable
/* Absolute path of the running `ae` binary itself. Besides seeding
 * get_exe_dir, compute_cache_key folds this file's mtime into the key:
 * the key already covered aetherc's mtime, but a rebuilt `ae` (whose
 * codegen-driving flags such as -Wformat live here) served stale
 * binaries until `ae cache clear`. */
#if defined(__OpenBSD__)
/* OpenBSD has no way to ask the kernel for a process's executable, so ae
 * takes it from argv[0] as main() received it: a name with a slash is a
 * path from the starting directory, one without is looked up in PATH as
 * the shell did. Resolved once in main(), before anything can chdir. */
static char g_ae_self_path[PATH_MAX];

static void ae_resolve_self(const char* argv0) {
    char resolved[PATH_MAX];
    if (!argv0 || !argv0[0]) return;
    if (strchr(argv0, '/')) {
        if (realpath(argv0, resolved)) snprintf(g_ae_self_path, sizeof(g_ae_self_path), "%s", resolved);
        return;
    }
    const char* path = getenv("PATH");
    if (!path) return;
    while (*path) {
        const char* end = strchr(path, ':');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        char probe[PATH_MAX];
        int w = snprintf(probe, sizeof(probe), "%.*s/%s", (int)len, len ? path : ".", argv0);
        if (w > 0 && (size_t)w < sizeof(probe) && access(probe, X_OK) == 0 && realpath(probe, resolved)) {
            snprintf(g_ae_self_path, sizeof(g_ae_self_path), "%s", resolved);
            return;
        }
        if (!end) break;
        path = end + 1;
    }
}
#endif

bool get_exe_path(char* buf, size_t size) {
#ifdef __APPLE__
    uint32_t sz = (uint32_t)size;
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        char resolved[PATH_MAX];
        /* Whole or not at all, as on Windows (#2888): cut, it named
         * another file. */
        if (realpath(buf, resolved) && strlen(resolved) < size) {
            memcpy(buf, resolved, strlen(resolved) + 1);
            return true;
        }
    }
#elif defined(__FreeBSD__)
    /* #1586: /proc/self/exe is Linux-only (FreeBSD has it only under a
     * mounted linprocfs, and even then per-reader). The portable
     * FreeBSD primitive is the KERN_PROC_PATHNAME sysctl (pid -1 =
     * current process); needs nothing mounted — the libuv idiom. */
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
    size_t len_fb = size;
    if (sysctl(mib, 4, buf, &len_fb, NULL, 0) == 0 && len_fb > 1) {
        buf[size - 1] = '\0';
        return true;
    }
    /* Fallback when the sysctl is denied (e.g. hardened jails):
     * procfs's native entry, iff mounted. */
    ssize_t plen = readlink("/proc/curproc/file", buf, size - 1);
    if (plen > 0) {
        buf[plen] = '\0';
        return true;
    }
#elif defined(__NetBSD__)
    /* NetBSD mounts no /proc by default; its sysctl names the executable
     * by pid (-1 = this process) under KERN_PROC_ARGS. */
    int mib[4] = { CTL_KERN, KERN_PROC_ARGS, -1, KERN_PROC_PATHNAME };
    size_t len_nb = size;
    if (sysctl(mib, 4, buf, &len_nb, NULL, 0) == 0 && len_nb > 1) {
        buf[size - 1] = '\0';
        return true;
    }
#elif defined(__OpenBSD__)
    size_t len_ob = strlen(g_ae_self_path);
    if (len_ob > 0 && len_ob < size) {
        memcpy(buf, g_ae_self_path, len_ob + 1);
        return true;
    }
#elif defined(__linux__)
    ssize_t len = readlink("/proc/self/exe", buf, size - 1);
    if (len > 0) {
        buf[len] = '\0';
        return true;
    }
#elif defined(_WIN32)
    DWORD len = GetModuleFileNameA(NULL, buf, (DWORD)size);
    if (len > 0 && len < (DWORD)size) {
        buf[len] = '\0';
        return true;
    }
#endif
    return false;
}

static bool get_exe_dir(char* buf, size_t size) {
    if (!get_exe_path(buf, size)) return false;
    char* slash = strrchr(buf, '/');
#ifdef _WIN32
    char* bslash = strrchr(buf, '\\');
    if (!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    if (!slash) return false;
    *slash = '\0';
    return true;
}

// --------------------------------------------------------------------------
// Toolchain discovery
// --------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Recursive directory walker: emits `-idirafter <path>` for `root` and every
// subdirectory it contains that holds a header, space-separated, into `out`.
// Used to build
// `tc.include_flags` dynamically rather than maintaining a hardcoded
// list (issue #329 follow-on item 2). The hardcoded list silently
// missed `std/bytes`, `std/cryptography`, `std/zlib`, `std/dl`,
// `std/config`, `std/actors`, and the entire `std/http*` tree as
// those modules landed; the walker doesn't.
//
// Returns 1 on success, 0 when the flag buffer cannot grow (out of
// memory); the callers warn that some directories were dropped.
// ---------------------------------------------------------------------------

/* Appends `<flag><path>` to the space-separated flag list in `out`: "-I" for
 * a directory searched before the compiler's own, "-idirafter " for one
 * searched after the compiler's and the system's. */
static int append_include_flag(char** out, size_t* out_size, size_t* pos,
                               const char* flag, const char* path) {
    size_t flag_len = strlen(flag);
    size_t path_len = strlen(path);
    size_t need = (*pos == 0 ? 0 : 1) + flag_len + path_len + 1;
    if (!str_buf_grow(out, out_size, *pos + need)) return 0;
    char* buf = *out;
    if (*pos != 0) buf[(*pos)++] = ' ';
    memcpy(buf + *pos, flag, flag_len);
    *pos += flag_len;
    memcpy(buf + *pos, path, path_len);
    *pos += path_len;
    buf[*pos] = '\0';
    return 1;
}

static int append_include_one_dir(char** out, size_t* out_size, size_t* pos, const char* path) {
    return append_include_flag(out, out_size, pos, "-I", path);
}

/* #3841: the headers of the toolchain's -idirafter directories, recorded
 * while tc_build_include_flags lists them: each name with the position of
 * its directory in the list, and the directories in that order. A name is
 * resolved to the first directory that has it, as the compiler searches
 * them. `s_hdr_ok` is 0 when a listing could not be recorded whole; the
 * compile line then names every directory. */
typedef struct { char* name; int dir; } HdrName;
static HdrName* s_hdr_names = NULL;
static int s_hdr_name_count = 0, s_hdr_name_cap = 0;
static char** s_hdr_dirs = NULL;
static int s_hdr_dir_count = 0, s_hdr_dir_cap = 0;
static int s_hdr_ok = 1;
static int s_hdr_recording = 0;

static void hdr_record_name(const char* name, size_t len) {
    if (!s_hdr_recording || !s_hdr_ok) return;
    if (s_hdr_name_count == s_hdr_name_cap) {
        int cap = s_hdr_name_cap ? s_hdr_name_cap * 2 : 256;
        HdrName* grown = realloc(s_hdr_names, sizeof(HdrName) * (size_t)cap);
        if (!grown) { s_hdr_ok = 0; return; }
        s_hdr_names = grown;
        s_hdr_name_cap = cap;
    }
    char* copy = malloc(len + 1);
    if (!copy) { s_hdr_ok = 0; return; }
    memcpy(copy, name, len);
    copy[len] = '\0';
    s_hdr_names[s_hdr_name_count].name = copy;
    s_hdr_names[s_hdr_name_count].dir = s_hdr_dir_count;   /* the one appended next */
    s_hdr_name_count++;
}

static void hdr_record_dir(const char* dir) {
    if (!s_hdr_recording || !s_hdr_ok) return;
    if (s_hdr_dir_count == s_hdr_dir_cap) {
        int cap = s_hdr_dir_cap ? s_hdr_dir_cap * 2 : 128;
        char** grown = realloc(s_hdr_dirs, sizeof(char*) * (size_t)cap);
        if (!grown) { s_hdr_ok = 0; return; }
        s_hdr_dirs = grown;
        s_hdr_dir_cap = cap;
    }
    s_hdr_dirs[s_hdr_dir_count] = strdup(dir);
    if (!s_hdr_dirs[s_hdr_dir_count]) { s_hdr_ok = 0; return; }
    s_hdr_dir_count++;
}

/* Does `dir` hold a C header? Only such a directory can resolve an include:
 * one without (a module of .ae and .c files, a directory of directories)
 * would only be one more place the compiler looks in vain. While the list
 * is being built (#3841) every header's name is recorded too. */
static int dir_has_header(const char* dir) {
#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*.h", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        found = 1;
        if (!s_hdr_recording) break;
        /* The pattern can match by a short name too: only a real `.h` is
         * recorded. */
        size_t n = strlen(fd.cFileName);
        if (n > 2 && strcmp(fd.cFileName + n - 2, ".h") == 0) hdr_record_name(fd.cFileName, n);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return found;
#else
    DIR* d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent* ent;
    while ((!found || s_hdr_recording) && (ent = readdir(d)) != NULL) {
        size_t n = strlen(ent->d_name);
        if (n > 2 && strcmp(ent->d_name + n - 2, ".h") == 0) {
            found = 1;
            hdr_record_name(ent->d_name, n);
        }
    }
    closedir(d);
    return found;
#endif
}

/* #2552: a runtime or std directory that holds a header goes after the
 * compiler's own and the system directories (-idirafter), not before them
 * (-I). A program needs these only for the headers Aether ships, whose names
 * no system header shares. Searched first, every system header a program
 * includes (<windows.h> pulls in dozens) was first looked for in each of
 * them, and on Windows one such probe of std/cryptography/sm3 came back
 * EINVAL, which gcc treats as fatal. A directory without a header is left
 * out: an installed tree has 224 directories and 98 hold a header, and the
 * longer flag still makes a shorter command than -I on every one of them.
 * A quoted include still finds a header next to the file that includes it
 * first. */
/* The vendored libfyaml's directories are left off the walk. Its build
 * (aether_libfyaml_vendored.c) names std/yaml/libfyaml/include with -I,
 * first on the line, so its <libfyaml.h> wins over a system libfyaml's, and
 * gcc drops a -I directory that also appears as -idirafter (it keeps the
 * system-chain entry): with the walk's -idirafter of the same directory,
 * /usr/include/libfyaml.h (another version) won and the source fallback
 * failed to compile on a box with libfyaml-dev. No program includes these
 * headers; std.yaml's own code reaches them through that -I. */
static int walk_skips_dir(const char* dir) {
    static const char* const skip[] = {
        "/yaml/libfyaml", "/yaml/libfyaml_compat",
        "\\yaml\\libfyaml", "\\yaml\\libfyaml_compat", NULL
    };
    size_t n = strlen(dir);
    for (int i = 0; skip[i]; i++) {
        size_t k = strlen(skip[i]);
        if (n >= k && strcmp(dir + n - k, skip[i]) == 0) return 1;
    }
    return 0;
}

static int walk_dirs_emit_includes(const char* root, char** out, size_t* out_size, size_t* pos) {
    if (!root || !*root) return 1;
    if (walk_skips_dir(root)) return 1;
    // The root itself first.
    if (dir_has_header(root)) {
        if (!append_include_flag(out, out_size, pos, "-idirafter ", root)) return 0;
        hdr_record_dir(root);   /* #3841 */
    }

#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", root);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 1;
    do {
        const char* name = fd.cFileName;
        if (name[0] == '.' &&
            (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s\\%s", root, name);
        if (!walk_dirs_emit_includes(child, out, out_size, pos)) {
            FindClose(h);
            return 0;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(root);
    if (!d) return 1;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        const char* name = ent->d_name;
        if (name[0] == '.' &&
            (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", root, name);
        struct stat st;
        if (stat(child, &st) != 0) continue;
        if (!S_ISDIR(st.st_mode)) continue;
        if (!walk_dirs_emit_includes(child, out, out_size, pos)) {
            closedir(d);
            return 0;
        }
    }
    closedir(d);
#endif
    return 1;
}

/* Set the toolchain root to printf output, whole, or end the run (#2862).
 * tc.root holds 1023 bytes; cut, the root named another directory, and
 * every path built from it (the compiler's, the library's, the sources')
 * pointed elsewhere. */
static void tc_set_root(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char* root = n < 0 ? NULL : (char*)malloc((size_t)n + 1);
    if (!root) {
        fprintf(stderr, "Error: out of memory building the toolchain root\n");
        exit(1);
    }
    va_start(ap, fmt);
    vsnprintf(root, (size_t)n + 1, fmt, ap);
    va_end(ap);
    if ((size_t)n >= sizeof(tc.root)) {
        fprintf(stderr, "Error: the toolchain root %s is %d bytes long; it can be at most %zu.\n",
                root, n, sizeof(tc.root) - 1);
        exit(1);
    }
    memcpy(tc.root, root, (size_t)n + 1);
    free(root);
}

/* Does `home` hold the directory `<home><share>` or the file `<home><lib>`
 * (either NULL to skip it)? */
static bool ae_home_has(const char* home, const char* share, const char* lib) {
    bool found = false;
    if (share) {
        char* p = ae_path_printf("%s%s", home, share);
        found = dir_exists(p);
        free(p);
    }
    if (!found && lib) {
        char* p = ae_path_printf("%s%s", home, lib);
        found = path_exists(p);
        free(p);
    }
    return found;
}

/* Whether tc.include_flags holds the list for the toolchain found last: a
 * later discover_toolchain may find another root, and its list is built
 * again on first use. */
static int s_include_flags_built = 0;

static bool same_source_file(const char* a, const char* b);

void discover_toolchain(void) {
    s_include_flags_built = 0;
    char exe_dir[1024] = {0};
    bool found_exe_dir = get_exe_dir(exe_dir, sizeof(exe_dir));

    // Strategy 1: Dev mode — ae sitting next to aetherc in build/.
    // Checked first so that ./build/ae always uses ./build/aetherc,
    // even when $AETHER_HOME points to an older installed version.
    // GUARD: The installed layout also has aetherc next to ae (in bin/),
    // so we verify that the parent directory contains runtime/ (repo root)
    // rather than lib/ or share/ (installed prefix).
    //
    // Path-construction note: we compose the runtime probe as
    // `<parent_dir>/runtime` (where parent_dir = exe_dir with the last
    // component stripped), NOT `<exe_dir>/../runtime`. Windows native
    // stat() does NOT canonicalise mid-path `..` reliably on MSYS2's
    // mingw-w64 build — `D:\a\aether\aether\build\..\runtime` was
    // failing stat() in CI even though the directory exists, because
    // the kernel was being handed a literal path with `..` in the
    // middle and mixed slashes. Same fix for `tc.root`. POSIX
    // tolerates mid-path `..` in stat(), so this is a no-op there.
    if (found_exe_dir) {
        char candidate[1024];
        snprintf(candidate, sizeof(candidate), "%s/aetherc" EXE_EXT, exe_dir);
        if (path_exists(candidate)) {
            char parent_dir[1024];
            strncpy(parent_dir, exe_dir, sizeof(parent_dir) - 1);
            parent_dir[sizeof(parent_dir) - 1] = '\0';
            char* tail_sep = strrchr(parent_dir, '/');
            if (!tail_sep) tail_sep = strrchr(parent_dir, '\\');
            if (tail_sep) *tail_sep = '\0';
            char runtime_dir[1024];
            if (ae_sprintf(runtime_dir, sizeof(runtime_dir), "%s/runtime", parent_dir) == 0
                && dir_exists(runtime_dir)) {
                strncpy(tc.root, parent_dir, sizeof(tc.root) - 1);
                tc.root[sizeof(tc.root) - 1] = '\0';
                strncpy(tc.compiler, candidate, sizeof(tc.compiler) - 1);
                tc.dev_mode = true;
                goto found_root;
            }
        }
    }

    // Strategy 2: $AETHER_HOME
    /* The directory it names, without trailing blanks, and every path
     * probed below it, whole; a root taken from it is set whole or refused
     * (tc_set_root). Copied into 1024 bytes, a longer one was cut: it named
     * another directory, and the compiler path built from it pointed
     * elsewhere (#2862). Kept for the run, as the static copy was. */
    const char* home = getenv("AETHER_HOME");
    if (home) {
        size_t len = strlen(home);
        while (len > 0 && (home[len-1] == '\r' || home[len-1] == '\n' || home[len-1] == ' '))
            len--;
        home = ae_path_printf("%.*s", (int)len, home);
    }
    /* An ae whose own prefix is an installed toolchain (aetherc beside it,
     * lib/aether or share/aether above it: an extracted release, a PREFIX
     * install) runs that toolchain, which Strategy 3 finds, and not the one
     * an unrelated $AETHER_HOME names. install.sh sets AETHER_HOME, so a
     * release unpacked elsewhere and put first on PATH compiled every
     * program with the install's older aetherc and runtime. The ae inside
     * $AETHER_HOME itself still follows it: that is the managed install,
     * whose current/ `ae use` switches. */
    bool own_prefix_wins = false;
    if (found_exe_dir && home && home[0]) {
        char* own_aetherc = ae_path_printf("%s/aetherc" EXE_EXT, exe_dir);
        char* own_lib = ae_path_printf("%s/../lib/aether", exe_dir);
        char* own_share = ae_path_printf("%s/../share/aether", exe_dir);
        char* own_prefix = ae_path_printf("%s/..", exe_dir);
        if (own_aetherc && own_lib && own_share && own_prefix &&
            path_exists(own_aetherc) && (dir_exists(own_lib) || dir_exists(own_share)) &&
            !same_source_file(own_prefix, home)) {
            own_prefix_wins = true;
            if (tc.verbose) fprintf(stderr, "[toolchain] %s is beside ae; AETHER_HOME=%s not used\n", own_aetherc, home);
        }
        free(own_aetherc); free(own_lib); free(own_share); free(own_prefix);
    }
    if (!own_prefix_wins && home && home[0] && dir_exists(home)) {
        // Prefer ~/.aether/current/ if a version symlink exists (ae version use)
        char* current_compiler = ae_path_printf("%s/current/bin/aetherc" EXE_EXT, home);
        if (path_exists(current_compiler)) {
            // Verify the installation has lib or share/aether — if neither,
            // the version was installed with a buggy ae that only extracted bin/.
            if (ae_home_has(home, "/current/share/aether", "/current/lib/aether/libaether.a")) {
                tc_set_root("%s/current", home);
                snprintf(tc.compiler, sizeof(tc.compiler), "%s", current_compiler);
                free(current_compiler);
                if (tc.verbose) fprintf(stderr, "[toolchain] compiler=%s (via current symlink)\n", tc.compiler);
                goto found_root;
            }
            // Check if the direct ~/.aether/ layout will work before warning —
            // install.sh puts files directly in AETHER_HOME, not under current/.
            if (!ae_home_has(home, "/share/aether", "/lib/aether/libaether.a")) {
                fprintf(stderr, "Warning: %s/current has bin/aetherc but no lib/ or share/, installation is incomplete.\n", home);
                fprintf(stderr, "Fix with: ae version install <version> or ./install.sh\n");
            }
            // Fall through to try other strategies
        }
        free(current_compiler);
        current_compiler = ae_path_printf("%s/current/aetherc" EXE_EXT, home);
        if (path_exists(current_compiler)) {
            // Flat layout: aetherc at root of current/ with no bin/ subdirectory.
            // This is a broken install (old ae version install bug). Check if
            // share/aether/ exists — if not, warn and skip so we fall through
            // to a working toolchain.
            if (ae_home_has(home, "/current/share/aether", NULL)) {
                tc_set_root("%s/current", home);
                snprintf(tc.compiler, sizeof(tc.compiler), "%s", current_compiler);
                free(current_compiler);
                if (tc.verbose) fprintf(stderr, "[toolchain] compiler=%s (via current symlink, flat layout)\n", tc.compiler);
                goto found_root;
            }
            // Also check for lib
            if (ae_home_has(home, NULL, "/current/lib/aether/libaether.a")) {
                tc_set_root("%s/current", home);
                snprintf(tc.compiler, sizeof(tc.compiler), "%s", current_compiler);
                free(current_compiler);
                goto found_root;
            }
            // Check if the direct ~/.aether/ layout will work before warning
            if (!ae_home_has(home, "/share/aether", "/lib/aether/libaether.a")) {
                fprintf(stderr, "Warning: %s/current has aetherc but no lib/ or share/, installation is incomplete.\n", home);
                fprintf(stderr, "Fix with: ae version install <version> or ./install.sh\n");
            }
            // Fall through to try other strategies
        }
        free(current_compiler);
        char* home_compiler = ae_path_printf("%s/bin/aetherc" EXE_EXT, home);
        if (tc.verbose) fprintf(stderr, "[toolchain] compiler=%s exists=%d\n", home_compiler, path_exists(home_compiler));
        // Verify AETHER_HOME has sources or lib, without which the build fails
        int home_complete = path_exists(home_compiler) &&
                            ae_home_has(home, "/share/aether", "/lib/aether/libaether.a");
        free(home_compiler);
        if (home_complete) {
            tc_set_root("%s", home);
            snprintf(tc.compiler, sizeof(tc.compiler), "%s/bin/aetherc" EXE_EXT, tc.root);
            goto found_root;
        }
        // AETHER_HOME is incomplete: fall through to other strategies
    }

    // Strategy 3: Relative to ae binary — installed layout ($PREFIX/bin/ae)
    // Detect installed layout by checking for lib/aether/ (canonical install
    // path) or share/aether/ (release ZIP).
    if (found_exe_dir) {
        char candidate[1024];
        bool is_installed = false;
        snprintf(candidate, sizeof(candidate), "%s/../lib/aether", exe_dir);
        if (dir_exists(candidate)) is_installed = true;
        if (!is_installed) {
            snprintf(candidate, sizeof(candidate), "%s/../share/aether", exe_dir);
            if (dir_exists(candidate)) is_installed = true;
        }
        if (is_installed) {
            // If a 'current' symlink exists (from ae version use), prefer it
            // so that version-managed stdlib files take priority over stale
            // files left by a previous install.sh in the parent directory.
            char current_root[1024];
            snprintf(current_root, sizeof(current_root), "%s/../current", exe_dir);
            if (dir_exists(current_root)) {
                char cs[1024], cl[1024];
                snprintf(cs, sizeof(cs), "%s/../current/share/aether", exe_dir);
                snprintf(cl, sizeof(cl), "%s/../current/lib/aether/libaether.a", exe_dir);
                if (dir_exists(cs) || path_exists(cl)) {
                    snprintf(tc.root, sizeof(tc.root), "%s/../current", exe_dir);
                    snprintf(tc.compiler, sizeof(tc.compiler), "%s/aetherc" EXE_EXT, exe_dir);
                    if (path_exists(tc.compiler)) goto found_root;
                }
            }
            snprintf(tc.root, sizeof(tc.root), "%s/..", exe_dir);
            snprintf(tc.compiler, sizeof(tc.compiler), "%s/aetherc" EXE_EXT, exe_dir);
            if (path_exists(tc.compiler)) goto found_root;
        }
    }

    // Strategy 4: CWD dev mode — ./build/aetherc
    if (path_exists("build/aetherc" EXE_EXT)) {
        /* The root is the working directory, read whole. One longer than
         * tc.root holds is named relative to itself, ".": the directory
         * build/aetherc was just found in, exact while the process runs
         * there. ae leaves its working directory only for an aether.toml
         * walk-up (manifest_walk_up), which reads the working directory
         * into 1024 bytes and so is not taken from one that long. Refused
         * (as 4bf49161 made it, #2862), a checkout that deep could not
         * build at all; cut, the root named another directory. A cwd that
         * cannot be read at all is "." too, as it always was. */
        char* cwd = ae_getcwd_whole();
        if (cwd && strlen(cwd) < sizeof(tc.root)) tc_set_root("%s", cwd);
        else strcpy(tc.root, ".");
        free(cwd);
        snprintf(tc.compiler, sizeof(tc.compiler), "%s/build/aetherc" EXE_EXT, tc.root);
        tc.dev_mode = true;
        goto found_root;
    }

    // Strategy 5: Standard install paths
    /* EXE_EXT so a hand-placed install resolves on Windows too. These are
     * POSIX-shaped paths, but under MSYS2 they are real mount points, and a
     * caller can equally have dropped the toolchain there deliberately. */
    const char* standard_paths[] = {
        "/usr/local/bin/aetherc" EXE_EXT,
        "/usr/bin/aetherc" EXE_EXT,
        NULL
    };
    for (int i = 0; standard_paths[i]; i++) {
        if (path_exists(standard_paths[i])) {
            strncpy(tc.compiler, standard_paths[i], sizeof(tc.compiler) - 1);
            tc.compiler[sizeof(tc.compiler) - 1] = '\0';
            strncpy(tc.root, standard_paths[i], sizeof(tc.root) - 1);
            char* slash = strrchr(tc.root, '/');
            if (slash) *slash = '\0';
            slash = strrchr(tc.root, '/');
            if (slash) *slash = '\0';
            goto found_root;
        }
    }

    fprintf(stderr, "Error: Aether compiler not found.\n");
#ifdef _WIN32
    fprintf(stderr, "\n");
    fprintf(stderr, "If you downloaded a release ZIP, make sure to:\n");
    fprintf(stderr, "  1. Extract the ZIP (e.g. to C:\\aether)\n");
    fprintf(stderr, "  2. Add C:\\aether\\bin to your PATH\n");
    fprintf(stderr, "  3. Restart your terminal\n");
    fprintf(stderr, "\n");
    fprintf(stderr, "Or set AETHER_HOME to the extraction folder:\n");
    fprintf(stderr, "  PowerShell: $env:AETHER_HOME = 'C:\\aether'\n");
    fprintf(stderr, "  cmd:        set AETHER_HOME=C:\\aether\n");
    fprintf(stderr, "\n");
    fprintf(stderr, "Download: https://github.com/aether-lang-dev/aether/releases\n");
#else
    fprintf(stderr, "Run 'make compiler' to build it, or set $AETHER_HOME.\n");
#endif
    exit(1);

found_root:
    // Propagate AETHER_HOME to child processes (aetherc) so module
    // resolution works even when the shell environment is not configured.
    // #2487: it replaces a value the environment already has. The root found
    // here is the toolchain whose aetherc and libaether this build uses, so
    // its std is the one to compile against: a dev-mode ./build/ae run with
    // AETHER_HOME naming an older install compiled that install's std with
    // the new compiler (`fs.write_atomic expects 3 arguments`, 0.627's
    // signature), whenever no std/ sat in the working directory.
#ifdef _WIN32
    {
        char env_buf[1100];
        snprintf(env_buf, sizeof(env_buf), "AETHER_HOME=%s", tc.root);
        _putenv(env_buf);
    }
#else
    setenv("AETHER_HOME", tc.root, 1);
#endif

    /* Resolve the SOURCE root once, now that root and dev_mode are settled.
     *
     * `tc.root` means two different things: the repo root in dev mode, and the
     * install PREFIX otherwise. The runtime/std sources sit directly under it
     * in the first case and under share/aether/ in the second, so every
     * consumer had to remember the difference. The native build path appended
     * share/aether/ itself; the --target=wasm source and include lists used a
     * bare tc.root, so an installed `ae` composed <prefix>/runtime/... and
     * emcc reported every runtime file missing. Deriving it here means a call
     * site can no longer get it wrong. */
    if (tc.dev_mode) {
        snprintf(tc.src_root, sizeof(tc.src_root), "%s", tc.root);
    } else {
        snprintf(tc.src_root, sizeof(tc.src_root), "%s/share/aether", tc.root);
    }

    if (tc.verbose) {
        fprintf(stderr, "[toolchain] root: %s\n", tc.root);
        fprintf(stderr, "[toolchain] src_root: %s\n", tc.src_root);
        fprintf(stderr, "[toolchain] compiler: %s\n", tc.compiler);
        fprintf(stderr, "[toolchain] dev_mode: %s\n", tc.dev_mode ? "yes" : "no");
    }

    // Check for precompiled library. Canonical install layout (both
    // `make install` and `install.sh`) places it under lib/aether/, so
    // contrib archives (libaether_<x>.a) live alongside it; downstream
    // consumers must pass `-L<prefix>/lib/aether` on the link line, or
    // use `ae cflags` which emits the right -L automatically.
    if (tc.dev_mode) {
        snprintf(tc.lib, sizeof(tc.lib), "%s/build/libaether.a", tc.root);
    } else {
        snprintf(tc.lib, sizeof(tc.lib), "%s/lib/aether/libaether.a", tc.root);
        /* #959: prefer the nested canonical archive, but fall back to a flat
         * lib/libaether.a if that's all the package shipped. The flat archive
         * is complete; the from-source fallback below is NOT (it omits the
         * io-poller, sandbox/capsicum, http2, string_seq, and caps runtime
         * sources), so a package that placed the archive flat — as the macOS
         * arm64 v0.331/0.332 packages did — silently produced an unlinkable
         * binary ("Undefined symbols ... _aether_io_poller_init"). Take the
         * complete flat archive over the incomplete source compile. */
        if (!path_exists(tc.lib)) {
            char flat[1024];
            snprintf(flat, sizeof(flat), "%s/lib/libaether.a", tc.root);
            if (path_exists(flat)) {
                snprintf(tc.lib, sizeof(tc.lib), "%s/lib/libaether.a", tc.root);
            }
        }
    }
    tc.has_lib = path_exists(tc.lib);
    /* #1333: a prebuilt libaether.a was compiled without -DAETHER_TRACE and
     * would satisfy the link with untraced objects, so a traced build compiles
     * the runtime from source. This sits with the other has_lib logic so the
     * from-source source list below is populated under the same decision. */
    if (g_trace) tc.has_lib = false;

    if (tc.verbose) {
        fprintf(stderr, "[toolchain] lib: %s (%s)\n", tc.lib,
                tc.has_lib ? "found" : "not found, using source fallback");
    }

    /* Toolchain-consistency check (aeb-ae-help-and-toolchain-feedback.md
     * #3). `make install` stamps the installed version into
     * lib/aether/VERSION next to libaether.a. When `ae` ends up
     * resolving a runtime archive whose stamp disagrees with the
     * compiler's own version — the classic split where a stale
     * `current` symlink shadows an older version dir — the only
     * symptom is a link failure with `undefined reference to
     * aether_*`, which points nowhere near the cause. Surface the
     * mismatch up front. Skipped in dev mode (build/ carries no
     * stamp, and the compiler + archive are always built together
     * there) and when the stamp is absent — absent means "cannot
     * check", not "mismatch", so the check never breaks an install
     * that predates the marker. */
    if (!tc.dev_mode && tc.has_lib) {
        char ver_path[1024];
        snprintf(ver_path, sizeof(ver_path), "%s/lib/aether/VERSION", tc.root);
        FILE* vf = fopen(ver_path, "r");
        if (vf) {
            char stamp[64] = {0};
            if (fgets(stamp, sizeof(stamp), vf)) {
                size_t sl = strlen(stamp);
                while (sl > 0 && (stamp[sl - 1] == '\n' || stamp[sl - 1] == '\r' ||
                                  stamp[sl - 1] == ' '  || stamp[sl - 1] == '\t')) {
                    stamp[--sl] = '\0';
                }
                if (sl > 0 && strcmp(stamp, AE_VERSION) != 0) {
                    fprintf(stderr,
                        "warning: toolchain version mismatch\n"
                        "  ae / aetherc : %s\n"
                        "  libaether.a  : %s  (%s)\n"
                        "  The runtime archive disagrees with the compiler. A link\n"
                        "  failure with 'undefined reference to aether_*' below means\n"
                        "  the archive predates the compiler, reinstall: make install\n",
                        AE_VERSION, stamp, tc.lib);
                }
            }
            fclose(vf);
        }
    }

    /* The include list is built where a command first asks for it
     * (tc_include_flags, #3834). */
}

/* The toolchain's include flags.
 *
 * Dynamic walk over the runtime/ and std/ subtrees rather than the
 * hardcoded list this used to hold: the hardcoded version silently
 * dropped new modules as they landed (`std/bytes`, `std/cryptography`,
 * `std/zlib`, `std/dl`, `std/config`, `std/actors`, all of `std/http*`
 * were missing on `main` until #329 surfaced it). The walker can't
 * miss anything; new modules are picked up the next build.
 *
 * Built on first use (#3834), not by discover_toolchain: only a compile or
 * link line and `ae cflags` read it, and the walk lists about 220
 * directories (11 ms of a 50 ms `ae run` cache hit on Windows), which every
 * other command, a cache hit included, paid for nothing. The string is the
 * one discover_toolchain built: the same directories, in the same order.
 * Never NULL; empty only when memory ran out before the first flag. */
static void tc_build_include_flags(void);

static int hdr_name_cmp(const void* a, const void* b);

const char* tc_include_flags(void) {
    if (!s_include_flags_built) {
        s_include_flags_built = 1;
        /* #3841: the headers each directory holds, recorded as it is listed. */
        for (int i = 0; i < s_hdr_name_count; i++) free(s_hdr_names[i].name);
        for (int i = 0; i < s_hdr_dir_count; i++) free(s_hdr_dirs[i]);
        s_hdr_name_count = s_hdr_dir_count = 0;
        s_hdr_ok = 1;
        s_hdr_recording = 1;
        tc_build_include_flags();
        s_hdr_recording = 0;
        if (s_hdr_ok && s_hdr_name_count > 1)
            qsort(s_hdr_names, (size_t)s_hdr_name_count, sizeof(HdrName), hdr_name_cmp);
    }
    return tc.include_flags ? tc.include_flags : "";
}

/* ---- The -idirafter directories one program needs (#3841) ----------------
 *
 * The toolchain list names every runtime and std directory that holds a
 * header, 53 in a source tree, and the compiler searches them for every
 * header a program includes that is not its own or the system's: hello's
 * preprocessing went from 73 to 62 ms with the 5 it needs. The directories
 * a compile needs are the ones its C files' includes resolve in, and the
 * includes of what those resolve to, in turn: a text scan of every
 * `#include` and `__has_include`, under an `#if` or not, which can only
 * keep a directory too many. A name resolves where the compiler would find
 * it: a quoted one beside the file that includes it first, then in the -I
 * directories ahead of the list (include/ and each module's @c_include
 * directory), then in the list's first directory that has it, then in the
 * Homebrew (LOCALBASE) include directory a macOS or FreeBSD line carries
 * after the list, whose headers are followed, though that directory is not
 * the list's to keep. The directories it keeps go on the line in the
 * list's order, as -idirafter (#2552: a user's or the system's header of
 * the same name still wins).
 *
 * Anything the scan cannot follow gives the whole list, as before: an
 * include through a macro, an `#include_next` (or `__has_include_next`),
 * a file it cannot read, more files than it holds, flags that move the
 * search (-I, -isystem, -iquote, -idirafter, -include, -imacros,
 * -iwithprefix, -nostdinc) or an @file response file, which may hold any
 * of them, in the user's cflags or in the $AE_CC / $CC
 * command itself, CPATH, C_INCLUDE_PATH or OBJC_INCLUDE_PATH set (each a
 * search list of the compiler's own), a header listing that was not
 * recorded whole, or memory running out.
 *
 * Header names are matched with case folded as well as exactly
 * (hdr_first_entries), so on a case-insensitive file system an include
 * spelled in another case still keeps its directory. */
#define PROGRAM_INCLUDE_SCAN_MAX 512

typedef struct {
    char** files;            /* found, scanned or waiting */
    int count, cap, next;
    unsigned char* need;     /* per s_hdr_dirs */
    const char** idirs;      /* -I directories, in order */
    int nidirs;
    /* Directories the compile searches after the list, none of them the
     * list's: the Homebrew (LOCALBASE) include directory. */
    const char* after[1];
    int nafter;
    int failed;
} IncludeScan;

#if defined(__APPLE__) || defined(__FreeBSD__)
/* The prefix Homebrew (macOS) or the ports (FreeBSD) install under:
 * HOMEBREW_PREFIX, else /opt/homebrew; LOCALBASE, else /usr/local
 * (macos_homebrew_flags says why). */
static const char* homebrew_prefix(void) {
#if defined(__APPLE__)
    const char* prefix = getenv("HOMEBREW_PREFIX");
    if (!prefix || !*prefix) prefix = "/opt/homebrew";
#else
    const char* prefix = getenv("LOCALBASE");
    if (!prefix || !*prefix) prefix = "/usr/local";
#endif
    return prefix;
}
#endif

/* The include directory of homebrew_prefix, when it exists and can be
 * quoted on a command line, which macos_homebrew_flags puts on a native
 * compile line after the list; NULL for none, and on every other platform.
 * Kept for the run. */
static const char* homebrew_include_dir(void) {
#if defined(__APPLE__) || defined(__FreeBSD__)
    static int asked = 0;
    static char* dir = NULL;
    if (!asked) {
        asked = 1;
        const char* prefix = homebrew_prefix();
        char* inc = ae_path_printf("%s/include", prefix);
        if (inc && strchr(prefix, '"') == NULL && dir_exists(inc)) dir = inc;
        else free(inc);
    }
    return dir;
#else
    return NULL;
#endif
}

/* Header names compared with ASCII case folded: on a case-insensitive file
 * system (Windows, macOS by default) `#include "Aether_Foo.h"` opens
 * aether_foo.h, and a scan that compared exactly took it for a system
 * header and left its directory off the line. */
static int hdr_fold_cmp(const char* a, const char* b) {
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y || !x) return x - y;
    }
}

static int hdr_name_cmp(const void* a, const void* b) {
    const HdrName* x = (const HdrName*)a;
    const HdrName* y = (const HdrName*)b;
    int c = hdr_fold_cmp(x->name, y->name);
    return c ? c : x->dir - y->dir;
}

/* Where a header `name` (no directory part) can resolve in the list, as
 * entries of s_hdr_names: *any, in the first directory holding it in any
 * case (what a case-insensitive file system opens), and *exact, in the
 * first holding it spelled exactly (what a case-sensitive one opens); -1 for
 * none. Both are kept, so the scan is right on either kind of file system,
 * at worst one directory too many. */
static void hdr_first_entries(const char* name, int* any, int* exact) {
    *any = *exact = -1;
    int lo = 0, hi = s_hdr_name_count - 1, at = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int c = hdr_fold_cmp(s_hdr_names[mid].name, name);
        if (c == 0) { at = mid; hi = mid - 1; }
        else if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    if (at < 0) return;
    /* The names equal but for case sit together, each run by directory. */
    for (int i = at; i < s_hdr_name_count && hdr_fold_cmp(s_hdr_names[i].name, name) == 0; i++) {
        int d = s_hdr_names[i].dir;
        if (*any < 0 || d < s_hdr_names[*any].dir) *any = i;
        if (strcmp(s_hdr_names[i].name, name) == 0 &&
            (*exact < 0 || d < s_hdr_names[*exact].dir)) *exact = i;
    }
}

/* `dir` and `name` joined, in a buffer the caller frees; NULL out of memory. */
static char* scan_join(const char* dir, size_t dlen, const char* name, size_t nlen) {
    char* p = malloc(dlen + 1 + nlen + 1);
    if (!p) return NULL;
    memcpy(p, dir, dlen);
    p[dlen] = '/';
    memcpy(p + dlen + 1, name, nlen);
    p[dlen + 1 + nlen] = '\0';
    return p;
}

/* `path` onto the scan, once (taken over; freed when already there). */
static void scan_push(IncludeScan* s, char* path) {
    if (!path) { s->failed = 1; return; }
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->files[i], path) == 0) { free(path); return; }
    }
    if (s->count >= PROGRAM_INCLUDE_SCAN_MAX) { free(path); s->failed = 1; return; }
    if (s->count == s->cap) {
        int cap = s->cap ? s->cap * 2 : 64;
        char** grown = realloc(s->files, sizeof(char*) * (size_t)cap);
        if (!grown) { free(path); s->failed = 1; return; }
        s->files = grown;
        s->cap = cap;
    }
    s->files[s->count++] = path;
}

static int scan_is_absolute(const char* p) {
    return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':');
}

/* A name the list does not hold, asked of the directories searched after it
 * (IncludeScan.after): the file found there is followed, so a header of its
 * that includes one only the list has keeps that directory. None of them is
 * the list's, so none is marked. */
static void scan_after(IncludeScan* s, const char* nm, size_t nlen) {
    for (int i = 0; i < s->nafter; i++) {
        char* p = scan_join(s->after[i], strlen(s->after[i]), nm, nlen);
        if (!p) { s->failed = 1; return; }
        if (path_exists(p)) { scan_push(s, p); return; }
        free(p);
    }
}

/* Where the include `name` of `file` resolves, onto the scan, its list
 * directory marked. A name in none of the places the scan knows is the
 * system's, and not followed. */
static void scan_resolve(IncludeScan* s, const char* file, const char* name, size_t nlen,
                         int quoted) {
    if (nlen == 0) { s->failed = 1; return; }
    char* nm = malloc(nlen + 1);
    if (!nm) { s->failed = 1; return; }
    memcpy(nm, name, nlen);
    nm[nlen] = '\0';
    if (scan_is_absolute(nm)) {
        if (path_exists(nm)) scan_push(s, nm);
        else free(nm);
        return;
    }
    if (quoted) {
        const char* cut = NULL;
        for (const char* q = file; *q; q++) if (*q == '/' || *q == '\\') cut = q;
        char* beside = cut ? scan_join(file, (size_t)(cut - file), nm, nlen)
                           : scan_join(".", 1, nm, nlen);
        if (!beside) { free(nm); s->failed = 1; return; }
        if (path_exists(beside)) { free(nm); scan_push(s, beside); return; }
        free(beside);
    }
    for (int i = 0; i < s->nidirs; i++) {
        char* p = scan_join(s->idirs[i], strlen(s->idirs[i]), nm, nlen);
        if (!p) { free(nm); s->failed = 1; return; }
        if (path_exists(p)) { free(nm); scan_push(s, p); return; }
        free(p);
    }
    if (!strchr(nm, '/') && !strchr(nm, '\\')) {
        /* The file pushed is the one the listing recorded, in its own case. */
        int found[2];
        hdr_first_entries(nm, &found[0], &found[1]);
        for (int k = 0; k < 2; k++) {
            if (found[k] < 0 || (k == 1 && found[1] == found[0])) continue;
            const HdrName* h = &s_hdr_names[found[k]];
            s->need[h->dir] = 1;
            scan_push(s, scan_join(s_hdr_dirs[h->dir], strlen(s_hdr_dirs[h->dir]), h->name,
                                   strlen(h->name)));
        }
        if (found[0] < 0) scan_after(s, nm, nlen);
        free(nm);
        return;
    }
    /* A name with a directory part: asked of each list directory (the file
     * system answers in its own case rules). */
    int d = -1;
    for (int i = 0; d < 0 && i < s_hdr_dir_count; i++) {
        char* p = scan_join(s_hdr_dirs[i], strlen(s_hdr_dirs[i]), nm, nlen);
        if (!p) { free(nm); s->failed = 1; return; }
        if (path_exists(p)) d = i;
        free(p);
    }
    if (d >= 0) {
        s->need[d] = 1;
        scan_push(s, scan_join(s_hdr_dirs[d], strlen(s_hdr_dirs[d]), nm, nlen));
    } else {
        scan_after(s, nm, nlen);
    }
    free(nm);
}

/* The name a `"..."` or `<...>` at `p` spells, its length in *len; NULL when
 * `p` is neither (a macro). */
static const char* scan_spelled(const char* p, size_t* len, int* quoted) {
    while (*p == ' ' || *p == '\t') p++;
    char close = *p == '"' ? '"' : *p == '<' ? '>' : 0;
    if (!close) return NULL;
    const char* end = strchr(p + 1, close);
    if (!end) return NULL;
    *quoted = close == '"';
    *len = (size_t)(end - p - 1);
    return p + 1;
}

/* Every `#include` and `__has_include` of `file`, resolved. */
static void scan_file(IncludeScan* s, const char* file) {
    FILE* f = fopen(file, "r");
    if (!f) { s->failed = 1; return; }
    char* line = NULL;
    size_t cap = 0;
    int got;
    while (!s->failed && (got = ae_read_line(f, &line, &cap)) > 0) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#') {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "include", 7) == 0 || strncmp(p, "import", 6) == 0) {
                p += strncmp(p, "include", 7) == 0 ? 7 : 6;
                /* #include_next resumes the search after the directory its
                 * file was found in, which the scan does not track: every
                 * directory. */
                if (strncmp(p, "_next", 5) == 0) { s->failed = 1; break; }
                size_t len;
                int quoted;
                const char* nm = scan_spelled(p, &len, &quoted);
                if (!nm) { s->failed = 1; break; }   /* an include through a macro */
                scan_resolve(s, file, nm, len, quoted);
            }
        }
        for (const char* h = strstr(line, "__has_include"); h && !s->failed;
             h = strstr(h + 1, "__has_include")) {
            const char* q = h + strlen("__has_include");
            int next = strncmp(q, "_next", 5) == 0;
            if (next) q += 5;
            while (*q == ' ' || *q == '\t') q++;
            if (*q != '(') continue;   /* `defined(__has_include)` and the like */
            if (next) { s->failed = 1; break; }   /* searched as #include_next is */
            size_t len;
            int quoted;
            const char* nm = scan_spelled(q + 1, &len, &quoted);
            if (!nm) { s->failed = 1; break; }
            scan_resolve(s, file, nm, len, quoted);
        }
    }
    if (got < 0) s->failed = 1;
    free(line);
    fclose(f);
}

/* Whether `args` (a command's arguments, or NULL) names an @file response
 * file: an `@` that starts a word, quoted or not, or an item of a comma
 * list (-Wp,@file). Read as text, as the flags above are: at worst a
 * needless fallback. */
static int args_name_response_file(const char* args) {
    if (!args) return 0;
    for (const char* p = args; *p; p++) {
        if (*p != '@') continue;
        char before = p == args ? ' ' : p[-1];
        if (before == ' ' || before == '\t' || before == '"' || before == '\'' || before == ',')
            return 1;
    }
    return 0;
}

/* The include flags of the compile of `c_file` (and the C files `extra`
 * and `config_c` list, compiled on the same line): the toolchain list's -I
 * and the -idirafter directories the compile needs, or the whole list. */
static const char* program_include_flags(const char* cc, const char* c_file,
                                         const char* extra, const char* config_c,
                                         const char* user_cflags, const char* ae_includes) {
    const char* full = tc_include_flags();
    /* Read as text, so they are found inside -Wp, and -Xpreprocessor too:
     * at worst a needless fallback. -iwithprefix covers -iwithprefixbefore,
     * --include the long forms (--include-directory and the rest). */
    static const char* const moves[] = { "-I", "-isystem", "-iquote", "-include", "-imacros",
                                         "-idirafter", "-iwithprefix", "-nostdinc", "--include",
                                         NULL };
    /* The arguments of the compiler command: what follows its program,
     * quoted or not (a path may hold any of the above). */
    const char* cc_args = "";
    if (cc) {
        while (*cc == ' ' || *cc == '\t') cc++;
        if (*cc == '"' || *cc == '\'') {
            const char* close = strchr(cc + 1, *cc);
            cc_args = close ? close + 1 : "";
        } else {
            cc_args = cc + strcspn(cc, " \t");
        }
    }
    for (int i = 0; moves[i]; i++) {
        if (user_cflags && strstr(user_cflags, moves[i])) return full;
        if (strstr(cc_args, moves[i])) return full;
    }
    /* An @file argument: a response file, whose flags the compiler reads
     * and the scan does not, so any of the above may be in it. */
    if (args_name_response_file(user_cflags) || args_name_response_file(cc_args)) return full;
    /* The compiler's own search lists from the environment: CPATH is
     * searched as -I is, ahead of the list, and the others as -isystem;
     * a header there can include one only the list has. */
    static const char* const env_lists[] = { "CPATH", "C_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
                                             NULL };
    for (int i = 0; env_lists[i]; i++)
        if (getenv(env_lists[i])) return full;
    if (!s_hdr_ok || s_hdr_dir_count == 0) return full;
    /* The list's own -I comes first: everything up to its first -idirafter. */
    const char* first = strstr(full, " -idirafter ");
    size_t head = first ? (size_t)(first - full) : strlen(full);

    IncludeScan s;
    memset(&s, 0, sizeof(s));
    if (homebrew_include_dir()) s.after[s.nafter++] = homebrew_include_dir();
    s.need = calloc((size_t)s_hdr_dir_count, 1);
    /* The -I directories: the list's own, then each @c_include one. */
    size_t ae_len = ae_includes ? strlen(ae_includes) : 0;
    char* idir_text = malloc(head + ae_len + 2);
    s.idirs = malloc(sizeof(char*) * (head + ae_len + 2));
    if (!s.need || !idir_text || !s.idirs) s.failed = 1;
    if (!s.failed) {
        char* w = idir_text;
        const char* srcs[2] = { full, ae_includes ? ae_includes : "" };
        size_t lens[2] = { head, ae_len };
        for (int k = 0; k < 2; k++) {
            const char* p = srcs[k];
            const char* end = p + lens[k];
            while (p < end) {
                while (p < end && *p == ' ') p++;
                if (p + 2 > end || p[0] != '-' || p[1] != 'I') break;
                p += 2;
                int q = p < end && *p == '"';
                if (q) p++;
                const char* stop = p;
                while (stop < end && (q ? *stop != '"' : *stop != ' ')) stop++;
                s.idirs[s.nidirs++] = w;
                memcpy(w, p, (size_t)(stop - p));
                w += stop - p;
                *w++ = '\0';
                p = stop + (q && stop < end ? 1 : 0);
            }
        }
    }
    if (!s.failed) scan_push(&s, strdup(c_file));
    const char* lists[2] = { extra, config_c };
    for (int k = 0; k < 2 && !s.failed; k++) {
        const char* cursor = lists[k] ? lists[k] : "";
        size_t lcap = strlen(cursor) + 1;
        char* tok = malloc(lcap);
        if (!tok) { s.failed = 1; break; }
        while (!s.failed && extras_next(&cursor, tok, lcap)) {
            size_t n = strlen(tok);
            if (n > 2 && strcmp(tok + n - 2, ".c") == 0) scan_push(&s, strdup(tok));
        }
        free(tok);
    }
    while (!s.failed && s.next < s.count) scan_file(&s, s.files[s.next++]);

    static char* out = NULL;
    static size_t out_cap = 0;
    const char* result = full;
    if (!s.failed) {
        size_t pos = head;
        if (str_buf_grow(&out, &out_cap, head + 1)) {
            memcpy(out, full, head);
            out[head] = '\0';
            int ok = 1, kept = 0;
            for (int d = 0; ok && d < s_hdr_dir_count; d++) {
                if (!s.need[d]) continue;
                ok = append_include_flag(&out, &out_cap, &pos, "-idirafter ", s_hdr_dirs[d]);
                kept++;
            }
            if (ok) {
                result = out;
                if (tc.verbose)
                    fprintf(stderr, "[include] %d of %d header directories, from %d files\n",
                            kept, s_hdr_dir_count, s.count);
            }
        }
    }
    if (result == full && tc.verbose)
        fprintf(stderr, "[include] every header directory (the includes could not all be followed)\n");
    for (int i = 0; i < s.count; i++) free(s.files[i]);
    free(s.files);
    free(s.need);
    free(idir_text);
    free(s.idirs);
    return result;
}

static void tc_build_include_flags(void) {
    if (tc.dev_mode) {
        size_t pos = 0;
        if (!tc.include_flags && str_buf_grow(&tc.include_flags, &tc.include_flags_cap, 0)) { /* first use */ }
        if (tc.include_flags) tc.include_flags[0] = '\0';
        /* Sized to hold the longest root and what is added to it, whole. */
        char rt[sizeof(tc.root) + sizeof("/runtime")], stdroot[sizeof(tc.root) + sizeof("/std")];
        snprintf(rt, sizeof(rt), "%s/runtime", tc.root);
        snprintf(stdroot, sizeof(stdroot), "%s/std", tc.root);
        /* #1420: the public embedder header (include/libaether.h) is not
         * under runtime/ or std/, so nothing put its directory on the include
         * path. runtime/libaether_caps.c includes it by name. */
        char pubinc[sizeof(tc.root) + sizeof("/include")];
        snprintf(pubinc, sizeof(pubinc), "%s/include", tc.root);
        if (!append_include_one_dir(&tc.include_flags, &tc.include_flags_cap, &pos, pubinc) ||
            !walk_dirs_emit_includes(rt, &tc.include_flags, &tc.include_flags_cap, &pos) ||
            !walk_dirs_emit_includes(stdroot, &tc.include_flags, &tc.include_flags_cap, &pos)) {
            // Buffer overflow — fall back to a minimal -I that gets
            // through the build. Caller will see warnings on missing
            // headers; the layout has outgrown the include_flags
            // capacity and needs to be bumped.
            fprintf(stderr,
                    "Warning: out of memory building the include list for the dev tree; some -I dirs dropped.\n");
        }

        // No libaether.a: the runtime is compiled from this tree, by the
        // list ae_runtime_srcs_ready reads.
    } else {
        // Installed layout: headers in include/aether/, source in
        // share/aether/. Walk both trees — include/ is the canonical
        // header location, share/ stays in the include-path while the
        // from-source fallback is supported (#329 is tracking the
        // longer-term question of dropping share/ source entirely).
        size_t pos = 0;
        if (!tc.include_flags && str_buf_grow(&tc.include_flags, &tc.include_flags_cap, 0)) { /* first use */ }
        if (tc.include_flags) tc.include_flags[0] = '\0';
        char inc_rt[sizeof(tc.root) + sizeof("/include/aether/runtime")];
        char inc_std[sizeof(tc.root) + sizeof("/include/aether/std")];
        char shr_rt[sizeof(tc.root) + sizeof("/share/aether/runtime")];
        char shr_std[sizeof(tc.root) + sizeof("/share/aether/std")];
        snprintf(inc_rt,  sizeof(inc_rt),  "%s/include/aether/runtime", tc.root);
        snprintf(inc_std, sizeof(inc_std), "%s/include/aether/std",     tc.root);
        snprintf(shr_rt,  sizeof(shr_rt),  "%s/share/aether/runtime",   tc.root);
        snprintf(shr_std, sizeof(shr_std), "%s/share/aether/std",       tc.root);
        /* #1420: include/aether/ itself holds the public embedder header
         * (libaether.h); the walks below only cover its runtime/ and std/
         * subtrees. */
        char inc_root[sizeof(tc.root) + sizeof("/include/aether")];
        snprintf(inc_root, sizeof(inc_root), "%s/include/aether", tc.root);
        int ok =
            append_include_one_dir(&tc.include_flags, &tc.include_flags_cap, &pos, inc_root) &&
            walk_dirs_emit_includes(inc_rt,  &tc.include_flags, &tc.include_flags_cap, &pos) &&
            walk_dirs_emit_includes(inc_std, &tc.include_flags, &tc.include_flags_cap, &pos) &&
            walk_dirs_emit_includes(shr_rt,  &tc.include_flags, &tc.include_flags_cap, &pos) &&
            walk_dirs_emit_includes(shr_std, &tc.include_flags, &tc.include_flags_cap, &pos);
        if (!ok) {
            fprintf(stderr,
                    "Warning: out of memory building the include list for the installed tree; some -I dirs dropped.\n");
        }

        // No libaether.a: the runtime is compiled from share/aether/, by
        // the list ae_runtime_srcs_ready reads.
    }
}

/* The runtime sources a build without libaether.a compiles, from MANIFEST:
 * build/MANIFEST in a source tree, share/aether/MANIFEST installed. Read
 * where a native link needs them, not when the toolchain is found: no
 * other command reads them (a wasm build compiles the list in
 * runtime/coop_runtime_sources.txt, a check compiles nothing), and failing
 * every command on a file only a native link reads stopped
 * `ae build --target=wasm` in a tree `make compiler ae` built. 0, said
 * why, when the list cannot be read. */
static int ae_runtime_srcs_ready(void) {
    if (tc.runtime_srcs && tc.runtime_srcs[0]) return 1;
    /* Sized to hold the longest root and what is added to it, whole. */
    char base[sizeof(tc.root) + sizeof("/share/aether")];
    char mpath[sizeof(base) + sizeof("/build/MANIFEST")];
    if (tc.dev_mode) {
        snprintf(base, sizeof(base), "%s", tc.root);
        snprintf(mpath, sizeof(mpath), "%s/build/MANIFEST", tc.root);
    } else {
        snprintf(base, sizeof(base), "%s/share/aether", tc.root);
        snprintf(mpath, sizeof(mpath), "%s/MANIFEST", base);
    }
    if (append_manifest_srcs(&tc.runtime_srcs, &tc.runtime_srcs_cap, mpath, base)) return 1;
    if (tc.dev_mode) {
        fprintf(stderr,
            "error: cannot build the runtime source list from %s\n"
            "  run `make stdlib` to regenerate it\n",
            mpath);
    } else {
        fprintf(stderr,
            "error: cannot build the runtime source list from %s\n"
            "  reinstall Aether, or copy build/MANIFEST from a source\n"
            "  tree to that path; it lists the sources to compile\n",
            mpath);
    }
    return 0;
}

// Expand ${VAR} occurrences in `src` against the process environment,
// writing into dst (NUL-terminated, truncated if needed). Unset vars
// expand to the empty string and emit a one-time stderr warning
// (clarity, not security — silent expansion to "" is the most
// surprising failure mode of this feature). `\$` is a literal `$`;
// bare `$VAR` (without braces) is NOT expanded — keeps the grammar
// tight and avoids ambiguity with `-L$LIB-foo`-style values. Shell
// `$(...)` command substitution is intentionally NOT supported
// (would let any aether.toml exec arbitrary commands at build time).
//
// SECURITY: name allowlist — only `AETHER_*` (uppercase letters,
// digits, underscore) is honoured. Anything else expands to empty
// + warning. The threat model: `aether.toml` is project-trusted,
// and the env var contribution is a side channel from whoever runs
// the build. By restricting names to a documented prefix, an
// attacker who can write arbitrary env (e.g. via a CI permission
// gap) can only hijack the contract this codebase declares — not
// e.g. ${PATH}, ${HOME}, or ${LD_PRELOAD}. The allowlist is
// deliberately conservative for v1; widening to a richer namespace
// can come later under review. Removing it entirely would not
// introduce a new RCE primitive (a hostile aether.toml can already
// put `-Wl,...` literally in link_flags), but the allowlist makes
// the *implicit* environment surface narrower and easier to audit.
//
// Why this is needed: aether.toml `[build] link_flags` / `cflags`
// values are copied verbatim into the gcc argv via posix_spawnp.
// No shell sees them, so `$(python3-config --ldflags --embed)` and
// raw `${VAR}` would reach gcc as literal text and fail. Containerised
// builds (aeb-ctr) probe the deploy host for host-specific runtime
// link flags and pass them in via env (-e VAR=…), so the toml needs
// a way to consume that. `${VAR}` is that way.
static bool env_var_name_allowed(const char* name, size_t n) {
    if (n < 8) return false;                       // "AETHER_" + ≥1
    if (memcmp(name, "AETHER_", 7) != 0) return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

/* Appends `n` bytes of `src` to the growing string *dst. 0 when out of
 * memory. */
static int expand_put(char** dst, size_t* len, size_t* cap, const char* src, size_t n) {
    if (!str_buf_grow(dst, cap, *len + n)) return 0;
    memcpy(*dst + *len, src, n);
    *len += n;
    (*dst)[*len] = '\0';
    return 1;
}

/* The expansion of `src` as a new string, sized to fit, for free(); NULL
 * when out of memory. It used to be written into each caller's fixed
 * buffer and cut at its end without a word, so a long `cflags`, or a
 * `${AETHER_*}` holding a whole `python3-config --ldflags`, lost flags
 * (#2534). */
static char* expand_env_vars(const char* src) {
    char* dst = NULL;
    size_t len = 0, cap = 0;
    if (!str_buf_grow(&dst, &cap, 0)) return NULL;
    dst[0] = '\0';
    for (size_t si = 0; src[si] != '\0'; ) {
        if (src[si] == '\\' && src[si + 1] == '$') {
            if (!expand_put(&dst, &len, &cap, "$", 1)) goto oom;
            si += 2;
            continue;
        }
        if (src[si] == '$' && src[si + 1] == '{') {
            const char* end = strchr(src + si + 2, '}');
            if (end) {
                char name[128];
                size_t n = (size_t)(end - (src + si + 2));
                if (n < sizeof(name)) {
                    memcpy(name, src + si + 2, n);
                    name[n] = '\0';
                    if (!env_var_name_allowed(name, n)) {
                        fprintf(stderr,
                            "ae: warning: aether.toml ${%s} not expanded "
                            "(only ${AETHER_*} env vars are honoured); "
                            "substituting empty string\n", name);
                    } else {
                        const char* v = getenv(name);
                        if (v) {
                            if (!expand_put(&dst, &len, &cap, v, strlen(v))) goto oom;
                        } else {
                            fprintf(stderr,
                                "ae: warning: aether.toml references "
                                "${%s} which is unset; substituting "
                                "empty string\n", name);
                        }
                    }
                    si = (size_t)(end - src) + 1;
                    continue;
                }
                // Name too long: fall through and copy the literal '$'.
            }
            // Unterminated ${: fall through and copy the literal '$'.
        }
        if (!expand_put(&dst, &len, &cap, src + si, 1)) goto oom;
        si++;
    }
    return dst;
oom:
    free(dst);
    return NULL;
}

/* `[build] defines = "A B"` in aether.toml, the project-level equivalent of
 * -D. A space-separated string rather than a TOML array because the toml
 * reader here returns scalars, and because these are bare names with no
 * spaces in them. Command-line -D adds to whatever the file declares. */
/* ---- Dependency resolution (#1901) ------------------------------ *
 *
 * `ae add` installs a package under ~/.aether/packages/<host>/<owner>/<repo>
 * and writes it into [dependencies], and until now nothing read it back: a
 * consumer had to know the cache layout and spell every importable
 * subdirectory in --lib by hand. The datastar-aether line reported this after
 * a hand-written resolver guessed the layout wrong (two path levels, not
 * three), silently fell through to a sibling checkout that happened to exist,
 * and stayed green for weeks while the package path had never once worked.
 *
 * The consumer therefore names ONLY the dependency. Where its importable
 * modules live is the PUBLISHING package's business, declared in its own
 * aether.toml:
 *
 *     [package]
 *     modules = "aether, selenium_core, selenium_core/drivermgr"
 *
 * so a package can rearrange directories in a patch release without breaking
 * anyone. There is deliberately NO fallback to the package root: real
 * packages are whole repositories (the reporter's has clojure/, crystal/, ci/
 * beside its Aether code), so joining the root would put non-module
 * directories on the search path and reintroduce exactly the layout coupling
 * this removes. A package that declares nothing exports nothing, and says so.
 */

/* Where `ae add` puts packages. Mirrors apkg's own layout. */
static void dep_packages_root(char* out, size_t osz) {
    snprintf(out, osz, "%s/.aether/packages", get_home_dir());
}

/* A field of the record `ae add` keeps beside a package it fetched,
 * `<package dir>.fetched` (#1362): `url`, `hash` and `version` lines that
 * ae-fetch and `ae add` wrote, or `error` in a failed fetch's. 1 with the
 * value in `out`, 0 when there is no record or no such field. A package
 * installed from a release artifact, or by git before #1362, has none. */
static int ae_fetch_record_get(const char* record, const char* field,
                               char* out, size_t osz) {
    out[0] = '\0';
    FILE* f = fopen(record, "r");
    if (!f) return 0;
    char line[2048];
    size_t fl = strlen(field);
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, field, fl) == 0 && line[fl] == ' ') {
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(out, osz, "%s", line + fl + 1);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* `name`'s value in `[section]` of `doc`, its key spelled bare or quoted (the
 * parser keeps a key's quotes), or NULL. */
static const char* ae_manifest_value(TomlDocument* doc, const char* section,
                                     const char* name) {
    if (!doc) return NULL;
    const char* v = toml_get_value(doc, section, name);
    if (!v || !*v) {
        char quoted[520];
        snprintf(quoted, sizeof(quoted), "\"%s\"", name);
        v = toml_get_value(doc, section, quoted);
    }
    return (v && *v) ? v : NULL;
}

/* Per-invocation overrides from --override name=path (#1901 part 2).
 * Bazel's --override_repository shape: leaves no trace in the manifest, which
 * is what "just this once" and "CI proving an unpublished branch" want. */
#define AE_MAX_OVERRIDES 32
static char g_ovr_name[AE_MAX_OVERRIDES][512];
static char g_ovr_path[AE_MAX_OVERRIDES][1024];
static int  g_ovr_count = 0;

void ae_dep_override_append(const char* spec) {
    const char* eq = strchr(spec, '=');
    if (!eq || eq == spec || !eq[1]) {
        fprintf(stderr, "Error: --override wants <dependency>=<path>, got '%s'\n", spec);
        return;
    }
    if (g_ovr_count >= AE_MAX_OVERRIDES) {
        fprintf(stderr, "Error: too many --override flags (max %d)\n", AE_MAX_OVERRIDES);
        return;
    }
    size_t nlen = (size_t)(eq - spec);
    if (nlen >= sizeof(g_ovr_name[0])) nlen = sizeof(g_ovr_name[0]) - 1;
    memcpy(g_ovr_name[g_ovr_count], spec, nlen);
    g_ovr_name[g_ovr_count][nlen] = '\0';
    snprintf(g_ovr_path[g_ovr_count], sizeof(g_ovr_path[0]), "%s", eq + 1);
    g_ovr_count++;
}

/* An MSYS or Cygwin drive path, `/c/Users/...` or `/cygdrive/c/Users/...`,
 * in the Windows spelling `C:/Users/...`, into `out`; NULL when `p` is not
 * one. The shells hand a native program such paths converted, but a path
 * written in a file (aether.toml's [patch]) reaches ae.exe as typed, where it
 * names `\c\Users` on the current drive. */
#ifdef _WIN32
static const char* ae_msys_drive_path(const char* p, char* out, size_t cap) {
    if (!p || p[0] != '/') return NULL;
    const char* d = p + 1;
    if (strncmp(d, "cygdrive/", 9) == 0) d += 9;
    if (!isalpha((unsigned char)d[0]) || (d[1] != '/' && d[1] != '\0')) return NULL;
    int n = snprintf(out, cap, "%c:/%s", toupper((unsigned char)d[0]), d[1] ? d + 2 : "");
    return (n >= 0 && (size_t)n < cap) ? out : NULL;
}
#endif

static const char* dep_unwrap_patch_value_raw(const char* v, char* buf, size_t bsz,
                                              const char* name);

/* The path a [patch] value names: dep_unwrap_patch_value_raw's, and on
 * Windows an MSYS drive path in the native spelling. */
static const char* dep_unwrap_patch_value(const char* v, char* buf, size_t bsz,
                                          const char* name) {
    const char* r = dep_unwrap_patch_value_raw(v, buf, bsz, name);
#ifdef _WIN32
    char native[1100];
    if (r && ae_msys_drive_path(r, native, sizeof(native))) {
        /* Copied only whole: a path that would not fit is left as written
         * (and refused as missing), never cut. */
        size_t len = strlen(native);
        if (len < bsz) {
            memcpy(buf, native, len + 1);
            r = buf;
        }
    }
#endif
    return r;
}

/* A [patch] value is either a bare path string or Cargo's inline table,
 * `{ path = "../selaenium" }` -- the shape the reporting ask quoted, so it
 * WILL be written. The TOML parser hands back the raw text for a table, so
 * pull `path` out of it here rather than letting the whole brace expression
 * reach dir_exists as a filename. Returns the input unchanged when it is not
 * a table, and NULL for a table with no usable `path` key -- a table naming
 * something else (a git URL, say) is not an override we can honour, and
 * quietly treating it as "no override" would be a silent wrong build. */
static const char* dep_unwrap_patch_value_raw(const char* v, char* buf, size_t bsz,
                                              const char* name) {
    while (*v == ' ' || *v == '\t') v++;
    if (*v != '{') return v;
    const char* k = strstr(v, "path");
    const char* q = k ? strchr(k, '"') : NULL;
    const char* e = q ? strchr(q + 1, '"') : NULL;
    if (!e) {
        fprintf(stderr,
            "Error: [patch] entry for '%s' is a table with no path = \"...\" key;\n"
            "       only a local path override is supported. Got: %s\n", name, v);
        return NULL;
    }
    size_t n = (size_t)(e - q - 1);
    if (n >= bsz) n = bsz - 1;
    memcpy(buf, q + 1, n);
    buf[n] = '\0';
    return buf;
}

/* An override for `name`, from --override (highest) or the manifest's
 * [patch] section. Returns NULL when the dependency is not overridden. */
/* `from_manifest` (may be NULL) is set to 1 when the override came from the
 * manifest's [patch] table rather than a --override flag: the former is a
 * path relative to the MANIFEST, the latter one the user typed at the cwd. */
static const char* dep_override_for(TomlDocument* doc, const char* name, int* from_manifest) {
    if (from_manifest) *from_manifest = 0;
    for (int i = 0; i < g_ovr_count; i++) {
        if (strcmp(g_ovr_name[i], name) == 0) return g_ovr_path[i];
    }
    if (doc) {
        /* [patch] keys are quoted in the file exactly as [dependencies] keys
         * are, and the parser keeps the quotes -- so look up both spellings
         * rather than silently never matching. */
        static char unwrapped[1024];
        const char* p = toml_get_value(doc, "patch", name);
        if (!p || !*p) {
            char quoted[520];
            snprintf(quoted, sizeof(quoted), "\"%s\"", name);
            p = toml_get_value(doc, "patch", quoted);
        }
        if (p && *p) {
            const char* v = dep_unwrap_patch_value(p, unwrapped, sizeof(unwrapped), name);
            if (v && from_manifest) *from_manifest = 1;
            return v;
        }
    }
    return NULL;
}

/* Append every module root a package declares. `root` is the package's
 * directory (cache or override). Returns the number appended, or -1 when the
 * package has no manifest / declares nothing. */
static int dep_append_module_roots(const char* root, const char* name) {
    char manifest[2048];
    snprintf(manifest, sizeof(manifest), "%s/aether.toml", root);
    if (!path_exists(manifest)) {
        fprintf(stderr,
            "Warning: dependency '%s' has no aether.toml, so it declares no\n"
            "         importable modules. Its maintainer needs a [package]\n"
            "         modules = \"...\" entry naming the directories to export.\n",
            name);
        return -1;
    }
    TomlDocument* pdoc = toml_parse_file(manifest);
    if (!pdoc) return -1;
    const char* mods = toml_get_value(pdoc, "package", "modules");
    if (!mods || !*mods) {
        fprintf(stderr,
            "Warning: dependency '%s' declares no [package] modules, so nothing\n"
            "         from it is importable.\n", name);
        toml_free_document(pdoc);
        return -1;
    }
    /* The list, and each module's paths below, whole (#2862): a fixed
     * buffer cut a long one, and the check then probed another file. */
    char* buf = ae_path_printf("%s", mods);
    int n = 0;
    for (char* tok = strtok(buf, " \t,"); tok; tok = strtok(NULL, " \t,")) {
        /* `modules = "."` is the explicit opt-in root export: it joins the
         * package ROOT itself onto the search path, so a package whose
         * modules live in `core/<name>.ae` and import each other with a dotted
         * package prefix (`import core.phonenumber`) is `ae add`-consumable
         * without giving up that namespacing. A normal entry names a module
         * and what joins is its PARENT (below); `.` has no leaf to strip and
         * no `.ae` file to check -- the root is the exported dir directly.
         * This stays opt-in (the publisher writes it), so the "package root
         * is never joined SPECULATIVELY" principle holds. */
        if (strcmp(tok, ".") == 0) {
            tc_lib_dir_append_one(root);
            n++;
            continue;
        }
        char* full = ae_path_printf("%s/%s", root, tok);
        /* A module is either a DIRECTORY holding module.ae or a single .ae
         * FILE -- `--lib D` resolves both `D/<name>/module.ae` and
         * `D/<name>.ae`, so a declaration must accept both or single-file
         * modules become undeclarable. The selaenium package that prompted
         * this issue is exactly that shape: `aether/webdriver.ae`, no
         * directory. Checking only for a directory rejected it. */
        char* as_file = ae_path_printf("%s.ae", full);
        int declared = dir_exists(full) || path_exists(as_file);
        free(as_file);
        if (!declared) {
            fprintf(stderr,
                "Warning: dependency '%s' declares module '%s', but neither\n"
                "         %s/ nor %s.ae exists in the installed package.\n",
                name, tok, tok, tok);
            free(full);
            continue;
        }
        /* `modules` names IMPORTABLE MODULES, not search paths. `--lib D`
         * means "D contains modules" -- aetherc looks for D/<name>.ae and
         * D/<name>/module.ae -- so what joins the path is each module's
         * PARENT. A package exporting `engine/util` puts `<root>/engine` on
         * the path, and `import util` resolves; appending the leaf itself
         * would make the module invisible under every spelling.
         *
         * Parents repeat (`frontend` and `engine` share the root), and
         * tc_lib_dir_append_one already drops duplicates. */
        char* slash = strrchr(full, '/');
        if (slash && slash > full) *slash = '\0';
        tc_lib_dir_append_one(slash && slash > full ? full : root);
        free(full);
        n++;
    }
    free(buf);
    toml_free_document(pdoc);
    return n;
}

static int path_is_absolute_any(const char* p) {
    return p && (p[0] == '/' || p[0] == '\\' ||
                 (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':'));
}

/* ---- Where the project manifest is (#2148) --------------------------------
 *
 * `ae build` finds an ancestor aether.toml by walking up and chdir-ing to
 * it (find_and_chdir_to_aether_toml, #280). `ae run`, `ae check`, `ae test`
 * and `ae inspect` cannot chdir: for `ae run` the process cwd is also the
 * cwd the PROGRAM starts in, so a script reading ./data.txt from src/ would
 * suddenly read <root>/data.txt. They read the manifest where it IS instead:
 * the readers below open ae_manifest_path(), and a manifest-relative path
 * they hand back (a [[bin]] path, an extra_sources entry, src/main.ae) goes
 * through manifest_relative() so it resolves from the invocation directory.
 * Before this, those four commands read aether.toml in the cwd only: the
 * same `ae run app.ae` from src/ compiled with no project symbols, no extra
 * sources and no dependency roots, silently a different program from
 * `ae build app.ae` in the same directory.
 *
 * Same rules as the walk-up: a manifest in the cwd wins, the walk stops at a
 * repository boundary (.git), and the drive/filesystem root is the last probe. */
static char g_manifest_dir[1024] = "";   /* ABSOLUTE dir of the manifest, "" when it is in cwd (or absent) */
static char g_manifest_sub[1024] = "";   /* the cwd relative to that dir, e.g. "src" */
static int  g_manifest_located  = 0;

/* Walk up from the cwd. Returns 1 with `dir` = the ancestor holding
 * aether.toml and `sub` = the cwd's path below it; 0 when the manifest is in
 * the cwd, absent, or beyond the repository. Shared by the chdir-ing walk-up
 * and the no-chdir readers so the two can never disagree on which manifest
 * a command means. */
static int manifest_walk_up(char* dir, size_t dir_size, char* sub, size_t sub_size) {
    dir[0] = '\0';
    sub[0] = '\0';
    if (path_exists("aether.toml")) return 0;
    char start_cwd[1024];
    if (!getcwd(start_cwd, sizeof(start_cwd))) return 0;
    char walk[1024];
    snprintf(walk, sizeof(walk), "%s", start_cwd);
    while (1) {
        char probe[1040];
        snprintf(probe, sizeof(probe), "%s/aether.toml", walk);
        if (path_exists(probe)) {
            size_t walk_len = strlen(walk);
            snprintf(dir, dir_size, "%s", walk);
            if (strncmp(start_cwd, walk, walk_len) == 0 &&
                (start_cwd[walk_len] == '/' || start_cwd[walk_len] == '\\'))
                snprintf(sub, sub_size, "%s", start_cwd + walk_len + 1);
            /* _getcwd() spells the sub-path with backslashes on Windows; the
             * manifest spells its paths with '/', and both spellings meet in
             * the [[bin]] path comparison. */
            for (char* q = sub; *q; q++) if (*q == '\\') *q = '/';
            return 1;
        }
        /* Do not walk OUT of a repository (see find_and_chdir_to_aether_toml
         * for the incident). `.git` is a directory in a checkout and a file
         * in a worktree; path_exists is regular-files-only. */
        char git_probe[1040];
        snprintf(git_probe, sizeof(git_probe), "%s/.git", walk);
        if (dir_exists(git_probe) || path_exists(git_probe)) return 0;
        char* slash = strrchr(walk, '/');
        char* bslash = strrchr(walk, '\\');
        if (bslash > slash) slash = bslash;
        if (!slash) return 0;
        if (slash > walk && slash[-1] == ':') {
            /* "C:\" is the drive root: a bare "C:" would name the drive's
             * current directory, so probe with the separator kept and stop. */
            slash[1] = '\0';
            char root_probe[1040];
            snprintf(root_probe, sizeof(root_probe), "%saether.toml", walk);
            if (path_exists(root_probe)) {
                snprintf(dir, dir_size, "%s", walk);
                size_t walk_len = strlen(walk);
                if (strncmp(start_cwd, walk, walk_len) == 0)
                    snprintf(sub, sub_size, "%s", start_cwd + walk_len);
                return 1;
            }
            return 0;
        }
        if (slash == walk) {
            /* At "/X": the parent is "/", one more probe there. */
            walk[1] = '\0';
            char root_probe[1040];
            snprintf(root_probe, sizeof(root_probe), "%saether.toml", walk);
            if (path_exists(root_probe)) {
                snprintf(dir, dir_size, "%s", walk);
                if (start_cwd[0] == '/') snprintf(sub, sub_size, "%s", start_cwd + 1);
                return 1;
            }
            return 0;
        }
        *slash = '\0';
    }
}

static void manifest_locate(void) {
    if (g_manifest_located) return;
    g_manifest_located = 1;
    manifest_walk_up(g_manifest_dir, sizeof(g_manifest_dir), g_manifest_sub, sizeof(g_manifest_sub));
}

/* The manifest this command reads: "aether.toml" in the cwd, or the
 * ancestor's, by absolute path. May not exist; callers path_exists() it. */
static const char* ae_manifest_path(void) {
    static char path[1100];
    manifest_locate();
    if (g_manifest_dir[0]) snprintf(path, sizeof(path), "%s/aether.toml", g_manifest_dir);
    else snprintf(path, sizeof(path), "aether.toml");
    return path;
}

/* A path the manifest states relative to itself (a [[bin]] path, an
 * extra_sources entry, src/main.ae), made usable from the cwd. Unchanged
 * when the manifest is in the cwd or the path is absolute. */
static const char* manifest_relative(const char* path, char* buf, size_t buf_size) {
    manifest_locate();
    if (!g_manifest_dir[0] || !path || path_is_absolute_any(path)) return path;
    snprintf(buf, buf_size, "%s/%s", g_manifest_dir, path);
    return buf;
}

/* A path the user typed relative to the cwd, as the manifest would spell it
 * (for matching against a [[bin]] path): "app.ae" from src/ is "src/app.ae". */
static const char* manifest_spelling(const char* path, char* buf, size_t buf_size) {
    manifest_locate();
    if (!g_manifest_sub[0] || !path || path_is_absolute_any(path)) return path;
    snprintf(buf, buf_size, "%s/%s", g_manifest_sub, path);
    return buf;
}

/* ---- The dependency graph (#1901, #2335) ---------------------------------
 *
 * A dependency's own [dependencies] are resolved too, transitively, so a
 * project lists only what it imports itself: a game that uses ae3d does not
 * have to declare ae3d's physics package, nor patch it to a path inside
 * ae3d's checkout. Walked breadth-first, so the project's direct
 * dependencies join the search path first, in manifest order.
 *
 * Where a package resolves, highest first:
 *   1. --override on the command line (a path from the cwd);
 *   2. the project manifest's [patch] -- the consumer wins over any
 *      dependency's patch for the same package;
 *   3. the [patch] of the manifest that declares the dependency, a path
 *      relative to THAT package's root, when a package is there: a patch to
 *      a submodule names an empty directory once the package comes from a
 *      forge's archive, which holds no submodules;
 *   4. the installed package under ~/.aether/packages.
 *
 * One package resolving to two places is an error naming both paths and
 * who required each: building against whichever was reached first would be
 * a silent wrong build. A package reached again at the same place (a
 * diamond) and a cycle are both fine. */

#define DEP_GRAPH_MAX 256

typedef struct {
    char name[512];
    char root[2048];
    char via[512];      /* the package that required it; "" for the project */
} DepNode;

static bool same_source_file(const char* a, const char* b);

/* A dependency key as written, without the quotes the TOML parser keeps. */
static void dep_key_name(const char* k, char* out, size_t osz) {
    out[0] = '\0';
    if (!k || !*k) return;
    size_t kl = strlen(k);
    if (kl >= 2 && k[0] == '"' && k[kl - 1] == '"') {
        snprintf(out, osz, "%.*s", (int)(kl - 2), k + 1);
    } else {
        snprintf(out, osz, "%s", k);
    }
}

/* The [patch] path `doc` gives `name`, or NULL. Keys are matched both bare
 * and quoted, as dep_override_for does. */
static const char* dep_patch_in(TomlDocument* doc, const char* name, char* buf, size_t bsz) {
    if (!doc) return NULL;
    const char* p = toml_get_value(doc, "patch", name);
    if (!p || !*p) {
        char quoted[520];
        snprintf(quoted, sizeof(quoted), "\"%s\"", name);
        p = toml_get_value(doc, "patch", quoted);
    }
    if (!p || !*p) return NULL;
    return dep_unwrap_patch_value(p, buf, bsz, name);
}

/* Does the directory `root` hold a package, that is, an aether.toml? */
static int dep_root_is_package(const char* root) {
    char manifest[2112];
    snprintf(manifest, sizeof(manifest), "%s/aether.toml", root);
    return path_exists(manifest);
}

/* Queue every [dependencies] entry of `doc`. `pkg_root` is the declaring
 * package's root, NULL for the project manifest itself (`root_doc`).
 * Returns -1 when a package resolves to two places, else 0. */
static int dep_graph_enqueue(DepNode* nodes, int* count, TomlDocument* root_doc,
                             TomlDocument* doc, const char* pkg_root,
                             const char* via, const char* pkgroot) {
    int n_entries = 0;
    TomlKeyValue* deps = toml_get_section_entries(doc, "dependencies", &n_entries);
    if (!deps || n_entries <= 0) return 0;
    int status = 0;
    for (int i = 0; i < n_entries; i++) {
        char name[512];
        dep_key_name(deps[i].key, name, sizeof(name));
        if (!*name) continue;

        char root[2048];
        char rel[2048];
        char unwrapped[1024];
        int overridden = 0;
        int from_manifest = 0;
        const char* ovr = dep_override_for(root_doc, name, &from_manifest);
        if (ovr) {
            /* The project's own [patch] is relative to the project manifest,
             * which may be an ancestor's under the no-chdir commands (#2148);
             * a --override path is the one the user typed at the cwd. */
            snprintf(root, sizeof(root), "%s",
                     from_manifest ? manifest_relative(ovr, rel, sizeof(rel)) : ovr);
            overridden = 1;
        } else if (pkg_root &&
                   (ovr = dep_patch_in(doc, name, unwrapped, sizeof(unwrapped))) != NULL) {
            if (path_is_absolute_any(ovr)) snprintf(root, sizeof(root), "%s", ovr);
            else snprintf(root, sizeof(root), "%s/%s", pkg_root, ovr);
            overridden = dep_root_is_package(root);
            if (!overridden) {
                fprintf(stderr,
                    "Note: %s patches %s to %s,\n"
                    "      which holds no package (a forge's archive leaves a submodule\n"
                    "      empty); using the installed one.\n", via, name, root);
            }
        }
        if (!overridden) snprintf(root, sizeof(root), "%s/%s", pkgroot, name);

        int seen = -1;
        for (int j = 0; j < *count; j++) {
            if (strcmp(nodes[j].name, name) == 0) { seen = j; break; }
        }
        if (seen >= 0) {
            if (!same_source_file(nodes[seen].root, root)) {
                fprintf(stderr,
                    "Error: dependency '%s' resolves to two places:\n"
                    "         %s (required by %s)\n"
                    "         %s (required by %s)\n"
                    "       One build can use only one. Patch it in the project's\n"
                    "       aether.toml to choose: [patch] \"%s\" = \"<path>\"\n",
                    name,
                    nodes[seen].root, nodes[seen].via[0] ? nodes[seen].via : "the project",
                    root, via[0] ? via : "the project", name);
                status = -1;
            }
            continue;
        }

        if (overridden) {
            /* An overridden build MUST say so. The failure this prevents is a
             * green local run against a working copy CI does not have --
             * named explicitly in the reporting ask, and the reason Cargo
             * prints its "Patching ..." line. */
            fprintf(stderr, "Overriding %s -> %s\n", name, root);
            if (!dir_exists(root)) {
                fprintf(stderr,
                    "Error: override path for '%s' does not exist: %s\n", name, root);
#ifdef _WIN32
                /* A POSIX path an MSYS shell knows (/tmp, /home) means
                 * nothing to ae.exe; a drive path (/c/...) was converted. */
                if (root[0] == '/')
                    fprintf(stderr,
                        "       ae.exe reads Windows paths: write it as C:/... (cygpath -m prints it)\n");
#endif
                continue;
            }
        } else if (!dir_exists(root)) {
            /* Name the missing dependency and the fix, rather than letting it
             * surface later as an unknown-module error. */
            if (via[0]) {
                fprintf(stderr,
                    "Error: dependency '%s' (required by %s) is not installed. Run:\n"
                    "    ae add %s\n", name, via, name);
            } else {
                fprintf(stderr,
                    "Error: dependency '%s' is not installed. Run:\n"
                    "    ae add %s\n", name, name);
            }
            continue;
        } else {
            /* #1362: the installed tree must be the one the declaring
             * manifest pins in [dependency-hashes]. The record `ae add` kept
             * names the hash it fetched; a package with no record (a release
             * artifact, a git clone from before #1362) is not checked.
             * Building against another tree would be a silent wrong build. */
            const char* pin = ae_manifest_value(doc, "dependency-hashes", name);
            char record[2112], installed[160];
            snprintf(record, sizeof(record), "%s.fetched", root);
            if (pin && ae_fetch_record_get(record, "hash", installed, sizeof(installed)) &&
                strcmp(pin, installed) != 0) {
                fprintf(stderr,
                    "Error: dependency '%s' is installed as another tree than %s pins:\n"
                    "         pinned     %s\n"
                    "         installed  %s\n"
                    "       Remove %s and run `ae add %s` to fetch the pinned tree.\n",
                    name, via[0] ? via : "aether.toml", pin, installed, root, name);
                status = -1;
                continue;
            }
        }

        if (*count >= DEP_GRAPH_MAX) {
            fprintf(stderr, "Error: more than %d packages in the dependency graph\n",
                    DEP_GRAPH_MAX);
            return -1;
        }
        DepNode* node = &nodes[(*count)++];
        snprintf(node->name, sizeof(node->name), "%s", name);
        snprintf(node->root, sizeof(node->root), "%s", root);
        snprintf(node->via, sizeof(node->via), "%s", via);
    }
    return status;
}

/* Resolve [dependencies] from the project manifest, and each dependency's
 * own, onto the module search path. Safe to call when there is no manifest
 * and no dependencies. Returns -1 when the graph is inconsistent (a package
 * resolving to two places); the caller stops rather than build against one
 * of them. */
int ae_resolve_dependencies(void) {
    /* The typed --lib flags, or else AETHER_LIB_DIR, come before what the
     * manifest adds. */
    tc_lib_dirs_seed_from_env();
    if (!path_exists(ae_manifest_path())) return 0;
    TomlDocument* doc = toml_parse_file(ae_manifest_path());
    if (!doc) return 0;

    char pkgroot[1024];
    dep_packages_root(pkgroot, sizeof(pkgroot));

    DepNode* nodes = calloc(DEP_GRAPH_MAX, sizeof(DepNode));
    if (!nodes) { toml_free_document(doc); return -1; }
    int count = 0;
    int status = dep_graph_enqueue(nodes, &count, doc, doc, NULL, "", pkgroot);

    for (int i = 0; i < count; i++) {
        dep_append_module_roots(nodes[i].root, nodes[i].name);
        char manifest[2100];
        snprintf(manifest, sizeof(manifest), "%s/aether.toml", nodes[i].root);
        if (!path_exists(manifest)) continue;
        TomlDocument* pdoc = toml_parse_file(manifest);
        if (!pdoc) continue;
        char via[512];
        snprintf(via, sizeof(via), "%s", nodes[i].name);
        char pkg_root[2048];
        snprintf(pkg_root, sizeof(pkg_root), "%s", nodes[i].root);
        if (dep_graph_enqueue(nodes, &count, doc, pdoc, pkg_root, via, pkgroot) < 0) {
            status = -1;
        }
        toml_free_document(pdoc);
    }

    free(nodes);
    toml_free_document(doc);
    return status;
}

/* The project's `[build] defines`, appended to whatever -D the command line
 * gave. Every command that compiles calls this: `ae run`, `ae check` and
 * `ae test` used to compile with NO project symbols while `ae build` had
 * them, so a `when defined(TEST_SERVER)` region the manifest declares was
 * present in the built binary and silently absent from `ae run` of the very
 * same file — no error, a different program. */
static void load_defines_from_toml(void) {
    if (!path_exists(ae_manifest_path())) return;
    TomlDocument* doc = toml_parse_file(ae_manifest_path());
    if (!doc) return;
    const char* val = toml_get_value(doc, "build", "defines");
    if (val) {
        char* expanded = expand_env_vars(val);
        if (!expanded) {
            fprintf(stderr, "ae: out of memory reading aether.toml [build] defines\n");
        } else {
            for (char* tok = strtok(expanded, " \t,"); tok; tok = strtok(NULL, " \t,")) {
                ae_define_append(tok);
            }
            free(expanded);
        }
    }
    toml_free_document(doc);
}

// Get link_flags from aether.toml [build] section
// Returns empty string if not found or no aether.toml.
// `${VAR}` occurrences are expanded against the process environment
// (see expand_env_vars()).
/* The Windows system libraries linking libaether requires (#347, and the
 * cflags gap the aether-ui line reported on 2026-08-25).
 *
 * ONE definition, used by both `ae build`'s own link line and
 * `ae cflags --libs`. They were separately maintained, and cflags carried
 * none of them -- so `ae build` linked fine while any external consumer
 * following the documented `gcc your.c $(ae cflags)` recipe got undefined
 * __imp_Sym* the moment libaether's panic symboliser was pulled in.
 *
 * That asymmetry is the actual bug: cflags is the contract for "what does
 * linking libaether require on this box", so `ae build`'s private knowledge
 * must never exceed it. Keeping one string is what makes that true by
 * construction rather than by remembering.
 *
 * Why each is here:
 *   ws2_32   Winsock2 -- aether_http/net are always compiled into the runtime
 *   crypt32 gdi32 user32 advapi32 bcrypt
 *            pulled in by static libssl/libcrypto
 *   dbghelp  SymInitialize/SymFromAddr, the panic stack-trace symboliser
 *            (CaptureStackBackTrace is kernel32 and always linked; the
 *            symbolisation half is not)
 *
 * Mirrors WIN_LINK_LIBS in the Makefile, minus -static, which is a link-mode
 * choice rather than a library and belongs to whoever drives the link. */
#if defined(_WIN32)
#define AETHER_WIN_SYSTEM_LIBS \
    "-lws2_32 -lcrypt32 -lgdi32 -luser32 -ladvapi32 -lbcrypt -ldbghelp"
#endif

static char* ae_flags_with_env(char* flags, const char* env_name, const char* what);

/* The link takes AETHER_LDFLAGS_EXTRA from the environment after the
 * manifest's link_flags, as compiles take AETHER_CFLAGS_EXTRA. */
static const char* get_link_flags(void) {
    /* Read once and kept for the process: every compile asks. */
    static char* flags = NULL;
    static bool checked = false;

    if (checked) return flags ? flags : "";
    checked = true;

    if (path_exists(ae_manifest_path())) {
        TomlDocument* doc = toml_parse_file(ae_manifest_path());
        if (doc) {
            const char* val = toml_get_value(doc, "build", "link_flags");
            if (val && !(flags = expand_env_vars(val))) {
                fprintf(stderr, "ae: out of memory reading aether.toml [build] link_flags\n");
            }
            toml_free_document(doc);
        }
    }
    flags = ae_flags_with_env(flags, "AETHER_LDFLAGS_EXTRA", "link flags");
    return flags ? flags : "";
}

// Read the `// aether-link: <tokens>` header codegen emits on the first line
// of the generated C, and return the tokens for the link command (#1549).
//
// The compiler computes this by unioning every `@link("...")` directive across
// the resolved import closure (emit_link_requirements(), codegen.c, #1259).
// That makes it TRANSITIVE — a module three imports deep contributes its own
// native deps — and, since it is derived from the AST, it also tracks
// conditional compilation: an `import` inside a losing `when defined(...)`
// region is gone before codegen, so its `@link` never appears here.
//
// That last property is why this is read rather than left to aether.toml.
// `link_flags` is static, so a hand-written `-lsqlite3` is passed on every
// build including the ones that dropped the import, which reintroduces exactly
// the coupling `when defined` removes. Two sources of truth for one fact, and
// only the compiler's tracks the code.
//
// Consumers keep override authority: these tokens are placed BEFORE
// aether.toml's link_flags on the command line. `-L` search paths stay the
// consumer's job — those are site-specific in a way a module cannot know.
//
// Toolchain-managed tokens SELECT their AETHER_*_LIBS group (#1988). The
// group retains pkg-config's search paths and static-link dependencies, and
// remains empty for a toolchain built with that backend disabled. Previously
// we discarded the tokens and appended every group unconditionally: even a
// hello-world needed all the optional dev libraries on the release runner.
enum {
    LINK_OPENSSL = 1u << 0,
    LINK_ZLIB    = 1u << 1,
    LINK_NGHTTP2 = 1u << 2,
    LINK_PCRE2   = 1u << 3,
    LINK_BROTLI  = 1u << 4,
    LINK_ZSTD    = 1u << 5,
    LINK_YAML    = 1u << 6,
};

static unsigned optional_link_requirement(const char* tok, size_t len) {
    static const struct { const char* token; unsigned requirement; } libs[] = {
        { "-lssl", LINK_OPENSSL }, { "-lcrypto", LINK_OPENSSL },
        { "-lz", LINK_ZLIB }, { "-lnghttp2", LINK_NGHTTP2 },
        { "-lpcre2-8", LINK_PCRE2 },
        { "-lbrotlienc", LINK_BROTLI }, { "-lbrotlidec", LINK_BROTLI },
        { "-lbrotlicommon", LINK_BROTLI },
        { "-lzstd", LINK_ZSTD }, { "-lfyaml", LINK_YAML },
    };
    for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        if (strlen(libs[i].token) == len &&
            strncmp(libs[i].token, tok, len) == 0)
            return libs[i].requirement;
    }
    return 0;
}

static bool token_is_platform_runtime(const char* tok, size_t len) {
    static const char* platform[] = {
        "-lpthread", "-ldl", "-lm",
    };
    for (size_t i = 0; i < sizeof(platform) / sizeof(platform[0]); i++) {
        if (strlen(platform[i]) == len && strncmp(platform[i], tok, len) == 0)
            return true;
    }
    return false;
}

static bool token_is_toolchain_managed(const char* tok, size_t len) {
    if (optional_link_requirement(tok, len)) return true;
    // Platform runtime libraries remain unconditional.
    return token_is_platform_runtime(tok, len);
}

bool ae_link_token_managed(const char* tok, size_t len) {
    static const char* const vendored[] = { "-laether_sqlite", "-lsqlite3", "-laether_xmp", "-lxmp" };
    for (size_t i = 0; i < sizeof(vendored) / sizeof(vendored[0]); i++)
        if (strlen(vendored[i]) == len && strncmp(vendored[i], tok, len) == 0) return true;
    return token_is_toolchain_managed(tok, len);
}

/* NULL when out of memory, after saying so. The string is kept for the
 * process and valid until the next call: it holds the whole line, where a
 * 1 KB line buffer and a 1 KB result dropped the flags past them (#2536). */
static const char* get_aether_link_flags(const char* c_file, unsigned* required) {
    static char* flags = NULL;
    static size_t flags_cap = 0;
    *required = 0;
    if (!c_file) return "";

    FILE* f = fopen(c_file, "r");
    if (!f) return "";

    // The header is emitted as the first line of the TU, but tolerate a few
    // leading lines rather than depending on exact placement.
    char* line = NULL;
    size_t line_cap = 0;
    const char* result = "";
    int lines_read = 0;
    int got = 0;
    while (lines_read < 8 && (got = ae_read_line(f, &line, &line_cap)) > 0) {
        lines_read++;
        const char* p = strstr(line, "// aether-link:");
        if (!p) continue;
        p += strlen("// aether-link:");
        while (*p == ' ') p++;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' '))
            n--;
        /* Every token kept comes from these n bytes once, one space apart,
         * so n + 1 bytes hold the result. */
        if (!str_buf_grow(&flags, &flags_cap, n + 1)) {
            got = -1;
            break;
        }
        // Record optional groups, then keep only non-managed tokens here.
        size_t out = 0;
        size_t i = 0;
        char platform[3][16];
        int nplatform = 0;
        while (i < n) {
            while (i < n && p[i] == ' ') i++;
            if (i >= n) break;
            size_t start = i;
            while (i < n && p[i] != ' ') i++;
            size_t tlen = i - start;
            *required |= optional_link_requirement(p + start, tlen);
            if (token_is_platform_runtime(p + start, tlen)) {
#ifdef _WIN32
                /* MinGW has libm but no libdl, and its threads are linked
                 * by the toolchain; only -lm can need re-placing there. */
                if (tlen != 3 || strncmp(p + start, "-lm", 3) != 0) continue;
#endif
#ifdef __OpenBSD__
                /* OpenBSD keeps dlopen in libc and ships no libdl: the link
                 * fails with "unable to find library -ldl" (std.audio's row
                 * in codegen's link table names it for every host). */
                if (tlen == 4 && strncmp(p + start, "-ldl", 4) == 0) continue;
#endif
                if (tlen < sizeof(platform[0]) && nplatform < 3) {
                    memcpy(platform[nplatform], p + start, tlen);
                    platform[nplatform++][tlen] = '\0';
                }
                continue;
            }
            if (token_is_toolchain_managed(p + start, tlen)) continue;
            if (out) flags[out++] = ' ';
            memcpy(flags + out, p + start, tlen);
            out += tlen;
        }
        /* The toolchain links -lm/-lpthread/-ldl for the runtime anyway, but
         * EARLIER on the line than these module archives, and a single-pass
         * linker cannot satisfy a later static archive from an earlier
         * library. contrib.sqlite's static amalgamation is the case (#1372):
         * it needs -lm, which a shared libsqlite3 used to bring itself. So
         * when module archives are here, any platform library the header
         * names goes AFTER them. Not by its position in the header: codegen
         * dedupes tokens first-seen, so std.audio's -lm ahead of contrib.
         * sqlite's would otherwise leave none after -lsqlite3. Not on Apple,
         * whose ld resolves archives without regard to order and warns about
         * a duplicate library on stdout. */
#ifndef __APPLE__
        for (int k = 0; out > 0 && k < nplatform; k++) {
            size_t tl = strlen(platform[k]);
            flags[out++] = ' ';
            memcpy(flags + out, platform[k], tl);
            out += tl;
        }
#endif
        flags[out] = '\0';
        result = flags;
        break;
    }

    free(line);
    fclose(f);
    if (got < 0) {
        fprintf(stderr, "Error: out of memory reading the @link flags in %s\n", c_file);
        return NULL;
    }
    return result;
}

// Read the `// aether-source: <path>` header lines codegen emits after the
// link line (#2125): the C files the modules of the import closure ship
// (`@source("lanes.c")` at the top of a module.ae, resolved by the compiler
// against the module's directory). One path per line, so a path with spaces
// survives; each is appended to the compile command, quoted, after the
// --extra / extra_sources files. Derived from the AST like the link line, so
// a `-D`-dropped import drops its sources with its libraries — a static
// extra_sources entry cannot do that and, for a module used by twenty bins,
// had to be restated in every one of them. Returns the space-separated,
// quoted list (empty when nothing in the closure declares a source), kept
// for the process and valid until the next call; NULL when out of memory,
// after saying so.
const char* get_aether_source_files(const char* c_file) {
    static char* files = NULL;
    static size_t files_cap = 0;
    if (!c_file) return "";
    FILE* f = fopen(c_file, "r");
    if (!f) return "";
    /* The lines sit at the top of the TU, the link line first; stop at the
     * first line that is not a `//` comment. Read whole (#2536): a link
     * line past a 2 KB buffer left a chunk that is not one, and every
     * source listed after it was dropped. */
    char* line = NULL;
    size_t line_cap = 0;
    size_t out = 0;
    int got;
    while ((got = ae_read_line(f, &line, &line_cap)) > 0) {
        if (strncmp(line, "//", 2) != 0) break;
        const char* p = strstr(line, "// aether-source:");
        if (!p) continue;
        p += strlen("// aether-source:");
        while (*p == ' ') p++;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' '))
            n--;
        if (n == 0) continue;
        if (!str_buf_grow(&files, &files_cap, out + n + 4)) {
            got = -1;
            break;
        }
        if (out) files[out++] = ' ';
        files[out++] = '"';
        memcpy(files + out, p, n);
        out += n;
        files[out++] = '"';
        files[out] = '\0';
    }
    free(line);
    fclose(f);
    if (got < 0) {
        fprintf(stderr, "Error: out of memory reading the @source files in %s\n", c_file);
        return NULL;
    }
    return out ? files : "";
}

/* Do two spellings name the same file on disk? A relative path from the
 * command line and the absolute one a module's `@source` resolved to are
 * the usual pair. Compared by identity where the platform has one (device
 * and inode) and by the canonical absolute path on Windows, where names are
 * case-insensitive; spellings that do not resolve are compared as written. */
static bool same_source_file(const char* a, const char* b) {
#ifdef _WIN32
    char fa[MAX_PATH], fb[MAX_PATH];
    if (!_fullpath(fa, a, sizeof(fa)) || !_fullpath(fb, b, sizeof(fb))) return strcmp(a, b) == 0;
    for (char* p = fa; *p; p++) if (*p == '/') *p = '\\';
    for (char* p = fb; *p; p++) if (*p == '/') *p = '\\';
    return _stricmp(fa, fb) == 0;
#else
    struct stat sa, sb;
    if (stat(a, &sa) == 0 && stat(b, &sb) == 0) {
        return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
    }
    return strcmp(a, b) == 0;
#endif
}

/* The --extra / extra_sources files, then the C files the modules of the
 * import closure ship (`@source`, #2125), each file once. A program that
 * names a module's C file itself (what a module asked for before it could
 * declare the file) and imports that module would otherwise compile it
 * twice and fail at link on every symbol in it. Written to `out` in the
 * quoted, space-separated form extras_next reads. */
const char* merge_source_lists(const char* extra, const char* module_sources) {
    static char* out = NULL;
    extra = extra ? extra : "";
    module_sources = module_sources ? module_sources : "";
    /* Every file is written back as it was read, quoted when it has a space
     * (as it already was, or it would have read as two) and one space from
     * the next, so the two lists' lengths, a separator and the terminator
     * bound the result: no append below can run out of room. A fixed 16 KiB
     * buffer used to drop the files past it, with a warning the build then
     * scrolled past to a link error (#2536). */
    size_t cap = strlen(extra) + strlen(module_sources) + 2;
    free(out);
    out = malloc(cap);
    if (!out) {
        fprintf(stderr, "Error: out of memory merging the source list.\n");
        return NULL;
    }
    out[0] = '\0';
    char path[4096];
    const char* cursor = extra;
    while (extras_next(&cursor, path, sizeof(path))) extras_append(out, cap, path);
    cursor = module_sources;
    while (extras_next(&cursor, path, sizeof(path))) {
        bool seen = false;
        const char* prior = out;
        char have[4096];
        while (!seen && extras_next(&prior, have, sizeof(have))) {
            if (same_source_file(have, path)) seen = true;
        }
        if (!seen) extras_append(out, cap, path);
    }
    return out;
}

/* The directory part of a path, "." when it has none. */
static void source_dir_of(const char* p, char* out, size_t cap) {
    snprintf(out, cap, "%s", p);
    char* slash = strrchr(out, '/');
#ifdef _WIN32
    char* bslash = strrchr(out, '\\');
    if (!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    if (slash) {
        if (slash == out) slash[1] = '\0';
        else *slash = '\0';
    } else {
        snprintf(out, cap, ".");
    }
}

/* After a failed link: name each --extra file that sits in the directory of
 * a file an imported module compiles in with `@source`. merge_source_lists
 * already drops an --extra file that IS a module's source, but not one
 * beside it that defines the same symbols: a module that took over its C
 * (aether-ui's `import ui` declares its backend, and its
 * aether_ui_control.c includes the driver or the no-op) leaves the old
 * --extra list's other files defining everything twice, and the linker's
 * wall of duplicate symbols named neither the --extra list nor the module.
 * Says nothing when no --extra file is beside a module's source. */
static void hint_extra_beside_module_sources(const char* c_file, const char* extra) {
    if (!c_file || !extra || !extra[0]) return;
    const char* srcs = get_aether_source_files(c_file);
    if (!srcs || !srcs[0]) return;
    char e[4096], s[4096], ed[4096], sd[4096];
    int shown = 0;
    const char* ec = extra;
    while (extras_next(&ec, e, sizeof(e))) {
        /* One that IS a module's source was merged away; not the cause. */
        bool is_module_source = false;
        const char* mc = srcs;
        while (!is_module_source && extras_next(&mc, s, sizeof(s)))
            if (same_source_file(e, s)) is_module_source = true;
        if (is_module_source) continue;
        source_dir_of(e, ed, sizeof(ed));
        const char* sc = srcs;
        while (extras_next(&sc, s, sizeof(s))) {
            source_dir_of(s, sd, sizeof(sd));
            if (!same_source_file(ed, sd)) continue;
            if (shown == 0)
                fprintf(stderr,
                    "hint: --extra names files beside the C an imported module compiles in itself (@source):\n");
            if (shown < 8) fprintf(stderr, "  --extra %s\n      beside @source %s\n", e, s);
            shown++;
            break;
        }
    }
    if (shown > 8) fprintf(stderr, "  (and %d more)\n", shown - 8);
    if (shown)
        fprintf(stderr,
            "  A module that now ships its own C may define what these files define, which\n"
            "  the linker reports as duplicate symbols. Drop them from --extra (or from\n"
            "  aether.toml's extra_sources) and let the import bring the module's C.\n");
}

/* Does the generated C define an entry point? codegen says so in the header
 * with `// aether-entry: main`, the way it reports link, source and include
 * requirements (see emit_entry_point).
 *
 * An executable link of a program with no main() fails in the LINKER, as
 * `undefined reference to WinMain` from MinGW or `undefined symbol: main`
 * from ld.lld -- a message about the C runtime that names nothing the user
 * wrote. The compiler cannot refuse such a file, because libraries, objects,
 * emitted C and every inspect-the-codegen test legitimately have no main;
 * only the executable link needs one, so this is where it is checked. */
static int c_file_has_entry(const char* c_file) {
    FILE* f = fopen(c_file, "r");
    if (!f) return 1;   /* nothing to judge by; let the link speak */
    /* Whole lines (#2536): the tail of a link line past a 512-byte buffer
     * does not start with `//`, and the scan stopped before the entry. */
    char* line = NULL;
    size_t cap = 0;
    int found = 0;
    int got;
    while ((got = ae_read_line(f, &line, &cap)) > 0) {
        if (strncmp(line, "//", 2) != 0) break;
        if (strncmp(line, "// aether-entry: main", 21) == 0) { found = 1; break; }
    }
    free(line);
    fclose(f);
    if (got < 0) return 1;   /* out of memory: no verdict either */
    return found;
}

/* Refuse to link an executable with no entry point, saying why. Returns 1
 * when the build may go on. */
static int require_entry_point(const char* c_file, const char* source) {
    if (c_file_has_entry(c_file)) return 1;
    fprintf(stderr,
        "Error: %s has no main(), so there is no executable to build.\n"
        "       To build it as a library, use --emit=lib (or --emit=obj for an\n"
        "       object file). --emit=both builds an executable as well, so it\n"
        "       needs a main() too.\n", source);
    return 0;
}

/* A module's `@cflags` and `@pkg_config` (codegen.c, emit_module_build_flags),
 * resolved: the compile flags (`*cflags`: the @cflags tokens, then pkg-config
 * --cflags and each found optional package's define) and the link flags
 * (`*libs`: pkg-config --libs). Both "" when no module in the closure
 * declares either, which is the common case, and no pkg-config runs then.
 *
 * pkg-config is $PKG_CONFIG when set, else `pkg-config`. A cross build
 * (--target) runs it only when $PKG_CONFIG is set: the host's would describe
 * the host's libraries, which is why the toolchain's own cross builds force
 * their pkg-config features off (docs/build-system.md). So without it a
 * required package fails the build, and an optional one counts as absent.
 *
 * A required package pkg-config cannot find fails the build here, naming
 * it, rather than as undefined symbols at the link. Computed once per
 * generated C file. Returns 0 after saying why when the build cannot go on. */
/* `<pkg> <what> <packages>`, its stdout as one line of words (a heap string
 * in `*out`, "" when it printed nothing). Returns the exit status, or
 * AE_SPAWN_FAILED when the program could not be started. */
static int pkg_config_query(const char* pkg, const char* what, const char* packages, char** out) {
    *out = NULL;
    char capture[1024];
    ae_private_temp_path(capture, sizeof(capture), "pkg-config.out");
    char* cmd = ae_strdup_printf("%s %s %s", pkg, what, packages);
    int rc = run_cmd_capture_stdout(cmd, capture);
    free(cmd);
    char* text = NULL;
    FILE* p = fopen(capture, "r");
    if (p) {
        char chunk[4096];
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), p)) > 0)
            ae_path_appendf(&text, "%.*s", (int)got, chunk);
        fclose(p);
    }
    remove(capture);
    if (!text) text = strdup("");
    if (!text) {
        fprintf(stderr, "Error: out of memory reading pkg-config's answer\n");
        exit(1);
    }
    /* One line of words: pkg-config ends with a newline (\r\n on Windows). */
    for (char* q = text; *q; q++)
        if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ') text[--n] = '\0';
    char* lead = text;
    while (*lead == ' ') lead++;
    memmove(text, lead, strlen(lead) + 1);
    *out = text;
    return rc;
}

/* Set while the cache key resolves a program's flags: a failure there costs
 * the key, and the build that follows says why. */
static int s_mbf_quiet = 0;

static int module_build_flags(const char* c_file, const char** cflags, const char** libs) {
    static char* done_for = NULL;
    static char* s_cflags = NULL;
    static char* s_libs = NULL;
    static int s_ok = 1;
    *cflags = "";
    *libs = "";
    if (!c_file) return 1;
    if (done_for && strcmp(done_for, c_file) == 0) {
        *cflags = s_cflags ? s_cflags : "";
        *libs = s_libs ? s_libs : "";
        return s_ok;
    }
    free(done_for);
    free(s_cflags);
    free(s_libs);
    done_for = strdup(c_file);
    s_cflags = NULL;
    s_libs = NULL;
    s_ok = 1;
    char* cf = NULL;
    char* lf = NULL;
    char* required = NULL;
    char* optional = NULL;   /* one directive a line */
    FILE* f = fopen(c_file, "r");
    if (!f) return 1;
    char* line = NULL;
    size_t line_cap = 0;
    int got;
    while ((got = ae_read_line(f, &line, &line_cap)) > 0) {
        if (strncmp(line, "//", 2) != 0) break;
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' '))
            line[--n] = '\0';
        static const char k_cflags[] = "// aether-cflags:";
        static const char k_req[] = "// aether-pkg-config:";
        static const char k_opt[] = "// aether-pkg-config-optional:";
        if (strncmp(line, k_cflags, sizeof(k_cflags) - 1) == 0)
            ae_path_appendf(&cf, "%s%s", cf ? " " : "", line + sizeof(k_cflags));
        else if (strncmp(line, k_req, sizeof(k_req) - 1) == 0)
            ae_path_appendf(&required, "%s%s", required ? " " : "", line + sizeof(k_req));
        else if (strncmp(line, k_opt, sizeof(k_opt) - 1) == 0)
            ae_path_appendf(&optional, "%s\n", line + sizeof(k_opt));
    }
    free(line);
    fclose(f);
    const char* pkg = getenv("PKG_CONFIG");
    int have_pkg = pkg && pkg[0];
    if (!have_pkg) pkg = "pkg-config";
    int cross = g_build_target != NULL && !have_pkg;
    if (required) {
        if (cross) {
            if (!s_mbf_quiet) fprintf(stderr,
                "Error: @pkg_config(\"%s\") in a cross build (--target=%s): the host's\n"
                "       pkg-config would give the host's libraries. Set PKG_CONFIG to the\n"
                "       target's (a pkg-config with PKG_CONFIG_SYSROOT_DIR and\n"
                "       PKG_CONFIG_LIBDIR set for it).\n", required, g_build_target);
            s_ok = 0;
        } else {
            /* Each package on its own, so the message names the missing one. */
            char* rest = required;
            while (s_ok && rest && *rest) {
                char* sp = strchr(rest, ' ');
                if (sp) *sp = '\0';
                char* out = NULL;
                int rc = pkg_config_query(pkg, "--exists", rest, &out);
                free(out);
                if (rc == AE_SPAWN_FAILED) {
                    if (!s_mbf_quiet) fprintf(stderr, "Error: @pkg_config(\"%s\"): could not run %s. Install pkg-config,\n"
                                    "       or set PKG_CONFIG to one.\n", rest, pkg);
                    s_ok = 0;
                } else if (rc != 0) {
                    if (!s_mbf_quiet) fprintf(stderr, "Error: @pkg_config: pkg-config finds no package '%s', which a module\n"
                                    "       this program imports requires. Install its development files,\n"
                                    "       or add the directory of its %s.pc to PKG_CONFIG_PATH.\n",
                            rest, rest);
                    s_ok = 0;
                }
                if (sp) *sp = ' ';
                rest = sp ? sp + 1 : NULL;
            }
            char* out = NULL;
            if (s_ok && pkg_config_query(pkg, "--cflags", required, &out) == 0 && out[0])
                ae_path_appendf(&cf, "%s%s", cf ? " " : "", out);
            free(out);
            out = NULL;
            if (s_ok && pkg_config_query(pkg, "--libs", required, &out) == 0 && out[0])
                ae_path_appendf(&lf, "%s%s", lf ? " " : "", out);
            free(out);
        }
    }
    /* Optional directives: "<packages> [-D<NAME>]", one a line. */
    for (char* o = optional; s_ok && !cross && o && *o; ) {
        char* nl = strchr(o, '\n');
        if (nl) *nl = '\0';
        char* def = strstr(o, " -D");
        if (def) *def = '\0';
        char* out = NULL;
        if (pkg_config_query(pkg, "--exists", o, &out) == 0) {
            free(out);
            out = NULL;
            if (pkg_config_query(pkg, "--cflags", o, &out) == 0 && out[0])
                ae_path_appendf(&cf, "%s%s", cf ? " " : "", out);
            free(out);
            out = NULL;
            if (pkg_config_query(pkg, "--libs", o, &out) == 0 && out[0])
                ae_path_appendf(&lf, "%s%s", lf ? " " : "", out);
            if (def) ae_path_appendf(&cf, "%s%s", cf ? " " : "", def + 1);
        }
        free(out);
        if (def) *def = ' ';
        o = nl ? nl + 1 : NULL;
    }
    free(required);
    free(optional);
    s_cflags = cf;
    s_libs = lf;
    *cflags = s_cflags ? s_cflags : "";
    *libs = s_libs ? s_libs : "";
    return s_ok;
}

/* The key part for a program's module flags (compute_cache_key): the flags
 * the `<depfile>.flags` file's header lines resolve to now, so a package
 * installed or removed, or another PKG_CONFIG_PATH, makes a new key. -1 when
 * the last build wrote no such file (no module of the program declared
 * any), 0 when they cannot be resolved (no key: the build will say why). */
int ae_module_flags_key(const char* flags_file, unsigned long long* h) {
    FILE* f = fopen(flags_file, "r");
    if (!f) return -1;
    fclose(f);
    const char* cflags;
    const char* libs;
    s_mbf_quiet = 1;
    int ok = module_build_flags(flags_file, &cflags, &libs);
    s_mbf_quiet = 0;
    if (!ok) return 0;
    unsigned long long x = 14695981039346656037ULL;
    for (const char* q = cflags; *q; q++) x = (x ^ (unsigned char)*q) * 1099511628211ULL;
    x = (x ^ '|') * 1099511628211ULL;
    for (const char* q = libs; *q; q++) x = (x ^ (unsigned char)*q) * 1099511628211ULL;
    *h = x;
    return 1;
}

/* After aetherc, before the publish key: the generated C's module flag lines
 * into `<depfile>.flags`, which the next key resolves (ae_module_flags_key).
 * Removed when the program has none, so a key stops paying for them. */
static void cache_note_module_flags(const char* c_file) {
    if (!g_emit_deps_path[0]) return;
    char* path = ae_strdup_printf("%s.flags", g_emit_deps_path);
    char* text = NULL;
    FILE* f = fopen(c_file, "r");
    if (f) {
        char* line = NULL;
        size_t cap = 0;
        while (ae_read_line(f, &line, &cap) > 0 && strncmp(line, "//", 2) == 0) {
            if (strncmp(line, "// aether-cflags:", 17) == 0 ||
                strncmp(line, "// aether-pkg-config", 20) == 0)
                ae_path_appendf(&text, "%s", line);
        }
        free(line);
        fclose(f);
    }
    if (text) {
        FILE* o = fopen(path, "w");
        if (o) {
            fputs(text, o);
            fclose(o);
        }
    } else {
        remove(path);
    }
    free(text);
    free(path);
}

const char* get_aether_module_libs(const char* c_file) {
    const char* cflags;
    const char* libs;
    return module_build_flags(c_file, &cflags, &libs) ? libs : NULL;
}

// Read the `// aether-include: <dir>` header lines codegen emits for the
// modules that declared a `@c_include` (#1986), as `-I"<dir>"` flags. The
// generated C includes the header by the name the module wrote, so the file
// stays portable; these say where that name resolves. Empty when no module
// in the closure asked for one, which is the common case. Kept for the
// process and valid until the next call; NULL when out of memory, after
// saying so.
/* Set while get_aether_include_dirs reads the -I part alone. */
static int s_include_dirs_only = 0;

const char* get_aether_include_flags(const char* c_file) {
    static char* flags = NULL;
    static size_t flags_cap = 0;
    if (!c_file) return "";
    FILE* f = fopen(c_file, "r");
    if (!f) return "";
    /* Whole lines, as for the @source list (#2536). */
    char* line = NULL;
    size_t line_cap = 0;
    size_t out = 0;
    int got;
    while ((got = ae_read_line(f, &line, &line_cap)) > 0) {
        if (strncmp(line, "//", 2) != 0) break;
        const char* p = strstr(line, "// aether-include:");
        if (!p) continue;
        p += strlen("// aether-include:");
        while (*p == ' ') p++;
        size_t n = strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ')) n--;
        if (n == 0) continue;
        if (!str_buf_grow(&flags, &flags_cap, out + n + 6)) {
            got = -1;
            break;
        }
        if (out) flags[out++] = ' ';
        flags[out++] = '-'; flags[out++] = 'I'; flags[out++] = '"';
        memcpy(flags + out, p, n);
        out += n;
        flags[out++] = '"';
        flags[out] = '\0';
    }
    free(line);
    fclose(f);
    if (got < 0) {
        fprintf(stderr, "Error: out of memory reading the @c_include directories in %s\n", c_file);
        return NULL;
    }
    /* The modules' @cflags and @pkg_config --cflags ride with the -I flags:
     * every compile of the generated C, native and cross, takes these. */
    if (s_include_dirs_only) return out ? flags : "";
    const char* mod_cflags;
    const char* mod_libs;
    if (!module_build_flags(c_file, &mod_cflags, &mod_libs)) return NULL;
    if (mod_cflags[0]) {
        size_t m = strlen(mod_cflags);
        if (!str_buf_grow(&flags, &flags_cap, out + m + 2)) {
            fprintf(stderr, "Error: out of memory reading the module cflags in %s\n", c_file);
            return NULL;
        }
        if (out) flags[out++] = ' ';
        memcpy(flags + out, mod_cflags, m + 1);
        out += m;
    }
    return out ? flags : "";
}

/* The `@c_include` -I flags alone, without the modules' build flags: what a
 * module's own @source file compiles with beside its module's flags
 * (compile_module_sources_apart). Heap, the caller frees; NULL when out of
 * memory. Read before get_aether_include_flags, whose buffer it shares. */
char* get_aether_include_dirs(const char* c_file) {
    s_include_dirs_only = 1;
    const char* r = get_aether_include_flags(c_file);
    s_include_dirs_only = 0;
    return r ? strdup(r) : NULL;
}

/* Whether codegen wrote any `// aether-source-flags:` line: some module of
 * the program ships C and declares @cflags or @pkg_config for it. */
int has_source_flags_lines(const char* c_file) {
    FILE* f = c_file ? fopen(c_file, "r") : NULL;
    if (!f) return 0;
    char* line = NULL;
    size_t cap = 0;
    int found = 0;
    while (!found && ae_read_line(f, &line, &cap) > 0 && strncmp(line, "//", 2) == 0)
        if (strncmp(line, "// aether-source-flags:", 23) == 0) found = 1;
    free(line);
    fclose(f);
    return found;
}

/* The flags one module @source file compiles with: its own module's @cflags,
 * its required packages' --cflags, and each optional package's --cflags and
 * define when found, from the file's `// aether-source-flags:` line
 * (emit_source_flags). "" for a file whose module declared none. Required
 * packages were checked by module_build_flags, which names a missing one.
 * Heap, the caller frees; NULL when out of memory. */
static char* source_file_module_flags(const char* c_file, const char* src) {
    FILE* f = fopen(c_file, "r");
    if (!f) return strdup("");
    char* line = NULL;
    size_t cap = 0;
    char* out = NULL;
    const char* pkg = getenv("PKG_CONFIG");
    if (!pkg || !pkg[0]) pkg = "pkg-config";
    while (!out && ae_read_line(f, &line, &cap) > 0 && strncmp(line, "//", 2) == 0) {
        static const char k[] = "// aether-source-flags: ";
        if (strncmp(line, k, sizeof(k) - 1) != 0) continue;
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        char* fields[4] = { line + sizeof(k) - 1, "", "", "" };
        for (int i = 1; i < 4; i++) {
            char* tab = strchr(fields[i - 1], '\t');
            if (!tab) break;
            *tab = '\0';
            fields[i] = tab + 1;
        }
        if (!same_source_file(fields[0], src)) continue;
        char* flags = strdup(fields[1]);
        if (fields[2][0]) {
            char* q = NULL;
            if (pkg_config_query(pkg, "--cflags", fields[2], &q) == 0 && q && q[0])
                ae_path_appendf(&flags, "%s%s", flags && flags[0] ? " " : "", q);
            free(q);
        }
        for (char* o = fields[3]; o && *o; ) {
            char* semi = strchr(o, ';');
            if (semi) *semi = '\0';
            char* def = strstr(o, " -D");
            if (def) *def = '\0';
            char* q = NULL;
            if (pkg_config_query(pkg, "--exists", o, &q) == 0) {
                free(q);
                q = NULL;
                if (pkg_config_query(pkg, "--cflags", o, &q) == 0 && q && q[0])
                    ae_path_appendf(&flags, "%s%s", flags && flags[0] ? " " : "", q);
                if (def) ae_path_appendf(&flags, "%s%s", flags && flags[0] ? " " : "", def + 1);
            }
            free(q);
            o = semi ? semi + 1 : NULL;
        }
        out = flags ? flags : strdup("");
    }
    free(line);
    fclose(f);
    return out ? out : strdup("");
}

// --------------------------------------------------------------------------
// C-backend compiler override: honor $AE_CC then $CC (mirrors the Makefile's
// CC=). This selects the compiler that turns Aether's generated C into the
// final object / executable / library; it never affects aetherc (the
// Aether->C front end, selected via tc.compiler). Returns NULL when neither
// is set, so each platform keeps its existing default (gcc on POSIX,
// WinLibs/gcc on Windows).
// --------------------------------------------------------------------------
const char* c_backend_env_override(void) {
    const char* cc = getenv("AE_CC");
    if (cc && *cc) return cc;
    cc = getenv("CC");
    if (cc && *cc) return cc;
    return NULL;
}

/* Whether compiler `cc` takes `flags` (a leading space, as the build lines
 * carry them): `text` is compiled with them, and when that fails, compiled
 * again without them and with AE_PROBE_ANY defined (the control). A refusal
 * is a failing probe whose control passes; a control that fails as well
 * says nothing about the flags, only that this form of compile does not run
 * on `cc`.
 *
 * #3810: so each form is tried in turn. -fsyntax-only first, as it writes
 * nothing; then -c into an object in the private temp directory, for a
 * driver that cannot check without writing: `zig cc` adds -c and its own
 * output path to every clang command and reads the object back from its
 * cache, so under -fsyntax-only, where clang writes none, every compile
 * failed with "FileNotFound", flags or not. That read as a refusal, and a
 * program nested past 256 brackets did not build with AE_CC="zig cc".
 * When no form tells, the answer is -1 ("cannot tell") for this process and
 * nothing is remembered; each caller says what that means for it.
 *
 * #3600: an answer that is told is remembered in the cache directory by
 * the compiler's identity, under the question asked (`base`, `flags` and
 * `text`: #3813's probe of the C runtime passes no flags, and two trees ask
 * about two runtimes), so later builds compile nothing. `name` names the
 * probe's files (`<name>.c`, `<name>.o`); the -v log shows each command, by
 * that name. 1 takes, 0 refuses, -1 cannot tell.
 *
 * `base` (a leading space, or "") is what both compiles are given: flags the
 * question is asked under rather than about, the project's cflags for the C
 * runtime's. The control took none of them, so a flag of the user's that
 * failed the probe alone (`-Werror -Wmissing-variable-declarations`, with a
 * text that defined what it had not declared) read as a refusal: the
 * compiler "targeted another C runtime". With the same `base` on both, such a
 * flag fails both and says nothing. Each text declares what it defines, and
 * its #error lines carry no apostrophe (an unpaired ' warns even in a block
 * the #if skips, so -Werror alone failed both), so a warning flag fails
 * neither. */
static int cc_probe_takes(const char* cc, const char* base, const char* flags, const char* name,
                          const char* text) {
    char* question = ae_strdup_printf("%s\n%s\n%s", base, flags, text);
    if (!question) return -1;
    int known = cache_probe_memo_get(cc, question);
    if (known >= 0) { free(question); return known; }
    char file[200], probe_c[1100], probe_o[1100];
    snprintf(file, sizeof(file), "%s.c", name);
    probe_o[0] = '\0';
    FILE* f =ae_private_temp_path(probe_c, sizeof(probe_c), file)   /* #3745 */
              ? fopen(probe_c, "w") : NULL;
    snprintf(file, sizeof(file), "%s.o", name);
    if (!f || !ae_private_temp_path(probe_o, sizeof(probe_o), file)) {
        if (f) { fclose(f); remove(probe_c); }
        free(question);
        return -1;
    }
    fputs(text, f);
    fclose(f);
    int answer = -1;
    for (int form = 0; form < 2 && answer < 0; form++) {
        char* out = form == 0 ? ae_strdup_printf(" -fsyntax-only")
                              : ae_strdup_printf(" -c -o \"%s\"", probe_o);
        char* probe = out ? ae_strdup_printf("%s%s%s%s \"%s\"", cc, base, flags, out, probe_c)
                          : NULL;
        if (probe && run_cmd_quiet(probe) == 0) {
            answer = 1;
        } else {
            char* control = out ? ae_strdup_printf("%s%s -DAE_PROBE_ANY%s \"%s\"", cc, base, out,
                                                   probe_c)
                                : NULL;
            if (control && run_cmd_quiet(control) == 0) answer = 0;
            free(control);
        }
        free(probe);
        free(out);
        remove(probe_o);
    }
    remove(probe_c);
    if (answer >= 0) cache_probe_memo_put(cc, question, answer);
    free(question);
    return answer;
}

/* The source fallback's optional library group `libs` (AETHER_OPENSSL_LIBS
 * and the like) when compiler `cc` links an empty program against it here,
 * else "". The fallback compiles the runtime without AETHER_HAS_OPENSSL and
 * the rest, so the runtime needs none of these; a module's `@link("-lssl")`
 * still asks for them, and std.http's does as well as a user module's that
 * calls OpenSSL itself. The group was passed either way, with the -L paths
 * of the box the toolchain was built on, and a std.http import failed with
 * "cannot find -lssl" wherever the library is not installed: every Windows
 * install driving the UCRT GCC ae downloads, which refuses the msvcrt
 * release archive. Kept when it links, so the user module still gets it.
 * Asked on each fallback build that needs the group, and not remembered in
 * the cache: the answer changes when the library is installed, and the
 * compiler's identity, which keys the cache, does not. `base` is the link's own flags that change what resolves
 * (-static on Windows). */
static const char* fallback_lib_if_links(const char* cc, const char* base, const char* libs,
                                         const char* what) {
    if (!libs || !libs[0]) return "";
    char exe[1100], src[1100];
    char exe_name[64], src_name[64];
    snprintf(src_name, sizeof(src_name), "ae_link_%s.c", what);
    snprintf(exe_name, sizeof(exe_name), "ae_link_%s" EXE_EXT, what);
    FILE* f = ae_private_temp_path(src, sizeof(src), src_name) ? fopen(src, "w") : NULL;
    if (!f) return libs;   /* cannot ask: the link says, as before */
    fputs("int main(void) { return 0; }\n", f);
    fclose(f);
    int links = 0;
    if (ae_private_temp_path(exe, sizeof(exe), exe_name)) {
        char* cmd = ae_strdup_printf("%s %s \"%s\" -o \"%s\" %s", cc, base, src, exe, libs);
        links = cmd && run_cmd_quiet(cmd) == 0;
        free(cmd);
        remove(exe);
    }
    remove(src);
    if (!links && tc.verbose)
        fprintf(stderr, "[toolchain] %s does not link here (%s); the runtime is compiled "
                        "without it, so it is left off the link\n", what, libs);
    return links ? libs : "";
}

/* #3574: " -fbracket-depth=N" when compiler `cc` takes it (Clang, Apple's
 * included), else "" (GCC refuses an option it does not know, and sets no
 * such limit). Blocks nest in the C as deep as in the source, and Clang
 * refuses C nested past 256 brackets unless told otherwise, so a program
 * the parser takes did not build there (AETHER_CLANG_DEPTH_CFLAGS says
 * what the number is). `cc` is asked once per process, by compiling an
 * empty file with the option (cc_probe_takes, which remembers the answer
 * per compiler). */
static const char* bracket_depth_flags(const char* cc) {
    static char* asked = NULL;
    static const char* answer = "";
    if (!cc || !*cc) return "";
    if (asked && strcmp(asked, cc) == 0) return answer;
    free(asked);
    asked = strdup(cc);
    answer = "";
    if (cc_probe_takes(cc, "", AETHER_CLANG_DEPTH_CFLAGS, "ae_bracket_probe",
                       "extern int ae_bracket_probe;\nint ae_bracket_probe;\n") == 1)
        answer = AETHER_CLANG_DEPTH_CFLAGS;
    return answer;
}

/* #3779: GCC caps how far inlining may grow one translation unit, at
 * inline-unit-growth percent of the unit (40 by default). The cap is sized
 * for a C file of ordinary length, and aetherc emits a whole program, its
 * modules and std included, as one unit: once a large program's inlining has
 * grown it 40%, GCC refuses every later candidate in it, hot or not. In
 * aephysics' joint grid that left the small maths of the solvers (a
 * rotation, a quaternion product, a 3x3 solve, each emitted static inline)
 * as real calls, `--param inline-unit-growth limit reached` on 2,671 call
 * sites, and a step 38% slower than with the cap raised. The budget is
 * AETHER_GCC_INLINE_UNIT_GROWTH percent, chosen by measurement (see
 * docs/build-system.md, "The inlining budget and GCC").
 *
 * GCC only: Clang has no such unit cap, and warns of a --param it does not
 * use. The compiler is asked once (and the answer kept by its identity, as
 * bracket_depth_flags keeps its own) whether it is GCC and takes the option.
 * Optimising builds only: -O0 inlines nothing, and --size asks for bytes,
 * which the default cap already weighs. A `--param inline-unit-growth=` the
 * user names, in the cflags or in the $AE_CC / $CC command, means none from
 * ae (see the check below). It changes the binary, and the build cache key reads it
 * through ae's own content hash: the number is compiled into ae. */
#define AETHER_GCC_INLINE_UNIT_GROWTH 100
#define AETHER_GCC_INLINE_CFLAGS " --param inline-unit-growth=" AE_DEPTH_TEXT(AETHER_GCC_INLINE_UNIT_GROWTH)
/* #3848: GCC (12 and later, at -O1 and up) records the false edge of a float
 * comparison `a > n` as the relation `a <= n`, which a NaN breaks, and
 * chains such relations: from `a > n` and `n > b` both false, with n a NaN,
 * it folds `a > b` to false for a = 1, b = 0. A program's float comparisons
 * then answer wrong (std.lanes' pick_max returned the min). With no relation
 * recorded in any block there is nothing to chain: the fold is gone at its
 * source, for generated C and, through the Makefile, the runtime's own C.
 * It cost nothing measurable on bench-core, where steering every float
 * comparison through the quiet builtins cost 2x on a float-min chain. The
 * parameter is GCC 12's; a GCC without it predates the optimiser it fixes.
 *
 * It goes on every GCC compile ae makes, -O0 included, where it changes
 * nothing: the -O level ae picks is not the only one, as `[build] cflags`,
 * AETHER_CFLAGS_EXTRA and the $AE_CC / $CC command can each say -O2 on a
 * --quick or `ae run` build. `ae cflags` prints it too, for C built by hand
 * from generated C. The backward threader's path oracle records relations
 * along a path whatever the limit says, but it chains none (only the
 * dominator oracle does), and GCC folds a single relation only with NaN
 * ruled out: the reduction and a variant whose comparisons meet only along a
 * threaded path answer right at -O3 with the limit (gcc_relation_limit).
 *
 * #4111: and no interprocedural bit propagation. GCC 15 and 16 at -O2 and
 * -Os merge the known bits of an argument wrongly when it reached the call
 * through a clamp (`if s < 1 { s = 1 }`): with one caller passing 2 and
 * another 1, the function was given 1 by both, or 0 for a value that varies.
 * The C is fully defined (tests/integration/gcc_ipa_bit_cp has it in ten
 * lines), so nothing the compiler emits can avoid it. The propagation of
 * whole constants and of ranges, which do the work, stay on. Not gated on a
 * version: the first bad release is not known, nor a fixed one. */
#define AETHER_GCC_RELATION_CFLAGS " --param relation-block-limit=0 -fno-ipa-bit-cp"
static const char* const k_gcc_flags_none = "";
static const char* const k_gcc_flags_inline = AETHER_GCC_INLINE_CFLAGS;
static const char* const k_gcc_flags_relation = AETHER_GCC_RELATION_CFLAGS;
static const char* const k_gcc_flags_both = AETHER_GCC_INLINE_CFLAGS AETHER_GCC_RELATION_CFLAGS;

/* What GCC `cc` takes, asked once and kept by its command: bit 1, the
 * inlining budget (it is GCC); bit 2, the relation limit as well. One probe
 * compile asks both, so a cold cache pays no more than it did for the budget
 * alone; only a GCC older than the relation limit asks the budget again on
 * its own. */
static int gcc_tuning_support(const char* cc) {
    static char* asked = NULL;
    static int answer = 0;
    if (!cc || !*cc) return 0;
    if (asked && strcmp(asked, cc) == 0) return answer;
    free(asked);
    asked = strdup(cc);
    answer = 0;
    /* Clang defines __GNUC__ too, and so does a compiler built on it (icx,
     * zig cc): __clang__ tells them apart. The control compile defines
     * AE_PROBE_ANY, so it passes on any compiler. */
    static const char* const is_gcc =
        "#if !defined(AE_PROBE_ANY) && (!defined(__GNUC__) || defined(__clang__))\n"
        "#error not GCC\n"
        "#endif\n"
        "extern int ae_inline_probe;\nint ae_inline_probe;\n";
    if (cc_probe_takes(cc, "", k_gcc_flags_both, "ae_inline_probe", is_gcc) == 1)
        answer = 3;
    else if (cc_probe_takes(cc, "", AETHER_GCC_INLINE_CFLAGS, "ae_inline_probe", is_gcc) == 1)
        answer = 1;
    return answer;
}

/* The relation limit (#3848) when compiler `cc` is a GCC that takes it,
 * else "". */
static const char* gcc_relation_flags(const char* cc) {
    if (!cc || !*cc) return k_gcc_flags_none;
    return (gcc_tuning_support(cc) & 2) ? k_gcc_flags_relation : k_gcc_flags_none;
}

/* The GCC flags a compile of generated C takes: the inlining budget (#3779)
 * on an optimising build, unless --coverage or --size, and unless the user
 * names a budget; the relation limit (#3848) on every build, -O0 included,
 * whatever the user names, since without it the program's float comparisons
 * can answer wrong at any -O level the user's own flags ask for. A cross
 * build asks it of its own compiler (ae_cross.c). */
const char* gcc_inline_budget_flags(const char* cc, bool optimize) {
    if (!cc || !*cc) return k_gcc_flags_none;
    int support = gcc_tuning_support(cc);
    /* A budget the user names wins, wherever it sits. In the cflags it would
     * win anyway, coming after this one; in the $AE_CC / $CC command it sits
     * ahead of every flag, and `AE_CC="gcc --param inline-unit-growth=50"`
     * got 100. So when either names one, ae gives none. */
    bool budget = optimize && !g_coverage && !g_size && (support & 1) &&
                  !strstr(cc, "inline-unit-growth") && !strstr(get_cflags(), "inline-unit-growth");
    bool relation = (support & 2) != 0;
    if (budget && relation) return k_gcc_flags_both;
    if (budget) return k_gcc_flags_inline;
    if (relation) return k_gcc_flags_relation;
    return k_gcc_flags_none;
}

static char* ae_read_file(const char* path, long* out_len);

/* The C runtime runtime/aether_crt_id.h names for compiler `cc`, as the
 * record spells it ("msvcrt mingw-w64 15", "glibc"), into `out`, by
 * preprocessing `header`; "" when it names none or the compiler cannot be
 * run. For the -v line only. */
static void crt_name_of(const char* cc, const char* flags, const char* header, char* out,
                        size_t outsz) {
    out[0] = '\0';
    char src[1100], got[1100];
    if (!ae_private_temp_path(src, sizeof(src), "ae_crt_name.c") ||
        !ae_private_temp_path(got, sizeof(got), "ae_crt_name.out")) return;
    FILE* f = fopen(src, "w");
    if (!f) return;
    fprintf(f, "%s\n#ifdef AETHER_CRT_NAME\nAETHER_CRT_RECORD AETHER_CRT_NAME\n#endif\n"
               "#ifdef AETHER_CRT_MINGW_MAJOR\nAETHER_CRT_MINGW AETHER_CRT_MINGW_MAJOR\n#endif\n",
            header);
    fclose(f);
    char* cmd = ae_strdup_printf("%s%s -E -P \"%s\"", cc, flags, src);
    if (cmd && run_cmd_capture_stdout(cmd, got) == 0) {
        FILE* g = fopen(got, "r");
        /* A C runtime's name ("msvcrt", "glibc") and a mingw-w64 major are
         * short; the precisions say how short, so a line of the compiler's
         * output is never copied whole into them. */
        char line[256], name[64] = "", mingw[32] = "";
        while (g && fgets(line, sizeof(line), g)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (strncmp(line, "AETHER_CRT_RECORD ", 18) == 0)
                snprintf(name, sizeof(name), "%.63s", line + 18);
            else if (strncmp(line, "AETHER_CRT_MINGW ", 17) == 0)
                snprintf(mingw, sizeof(mingw), "%.31s", line + 17);
        }
        if (g) fclose(g);
        if (name[0] && mingw[0]) snprintf(out, outsz, "%s mingw-w64 %s", name, mingw);
        else snprintf(out, outsz, "%s", name);
    }
    free(cmd);
    remove(src);
    remove(got);
}

/* #3813: a prebuilt libaether.a is linked only when its C runtime is the one
 * compiler `cc` builds against. The archive is compiled against one C
 * runtime's headers and imports that runtime's symbols: MinGW GCC's msvcrt
 * headers declare _setjmp as an msvcrt import, and AE_CC="zig cc", which
 * links UCRT, failed on "undefined symbol: __declspec(dllimport) _setjmp" as
 * soon as a program used try; two C runtimes in one program disagree on FILE,
 * errno and the heap besides. On Windows the mingw-w64 major counts too: the
 * import libraries differ (an archive MSYS2's mingw-w64 15 built imported
 * _strtof_l, which mingw-w64 12, WinLibs GCC 14.2 and msvcrt like it, does
 * not provide, until the runtime stopped calling it on msvcrt, #3818).
 *
 * `make` records the archive's runtime beside it (libaether.crt, from
 * runtime/aether_crt_id.h, read by cache_crt_record_read): the name on the
 * first line, `mingw-w64 <major>` on the second where there is one. The
 * compiler is asked, through the same header, whether it targets that
 * runtime (and that mingw-w64), with cc_probe_takes, the answer remembered
 * by its identity. On a mismatch the archive is not linked and the runtime
 * is compiled from source with `cc`, as a --trace build does (#1333), and
 * cached for it (ae_cached_runtime).
 *
 * The record also names the compiler that built the archive (`cc <id>`, its
 * identity as the cache key has it), when that compiler given no flags
 * targets the recorded runtime. A build by that same compiler with no
 * cflags is not asked: the archive is its own and links. Asking was one
 * more compiler start on every cold cache, about 25 ms on Windows, and an
 * eighth of a cold build of benchmarks/core/compile_heavy.ae. Any other
 * compiler, or any cflags, is asked as before.
 *
 * The archive is linked as before when there is nothing to compare: an
 * archive with no record (one an older tree built, or a platform with one C
 * runtime), no header to ask with, or a compiler that cannot be asked.
 *
 * A toolchain can carry archives for other C runtimes (#4013): each a whole
 * lib directory of its own in a directory under the first archive's, with
 * its own record, its contrib archives and the libraries its link names
 * (the Windows release's lib/ucrt/: the runtime, OpenSSL and zlib built by
 * the UCRT compiler `ae` installs, which ships neither library). Refused, the
 * check moves tc.lib to the next of them, in name order, and asks again;
 * everything derived from tc.lib (-L, contrib/, the manifest object, the
 * record and the remembered decision) follows it. Only when every one is
 * refused is the runtime compiled from source, with tc.lib the first again.
 * A toolchain with none asks exactly as before. */
static int g_crt_refused = 0;   /* archive_crt_check refused libaether.a */

int ae_archive_crt_refused(void) { return g_crt_refused; }

/* The archive the toolchain found, before any move to another runtime's. */
static char s_lib_first[sizeof(tc.lib)] = "";

/* `lib`'s directory, into `dir`. */
static void lib_dir_of(const char* lib, char* dir, size_t cap) {
    snprintf(dir, cap, "%s", lib);
    char* slash = strrchr(dir, '/');
    char* bslash = strrchr(dir, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (slash) *slash = '\0';
    else dir[0] = '\0';
}

/* Whether `<dir>/<name>` is another runtime's lib directory: an archive and
 * its record. */
static int archive_variant_at(const char* dir, const char* name) {
    if (!strcmp(name, ".") || !strcmp(name, "..")) return 0;
    char* a = ae_path_printf("%s/%s/libaether.a", dir, name);
    char* r = ae_path_printf("%s/%s/libaether.crt", dir, name);
    int ok = a && r && path_exists(a) && path_exists(r);
    free(a);
    free(r);
    return ok;
}

/* The name, after `after` (all of them for ""), first in byte order, of a
 * directory under `dir` that holds another runtime's archive, into `best`
 * (empty when there is none). */
static void archive_variant_after(const char* dir, const char* after, char* best, size_t cap) {
    best[0] = '\0';
#ifdef _WIN32
    char* pattern = ae_path_printf("%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = pattern ? FindFirstFileA(pattern, &fd) : INVALID_HANDLE_VALUE;
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char* name = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
#else
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        const char* name = e->d_name;
#endif
        if (strlen(name) >= cap || strcmp(name, after) <= 0) continue;
        if (best[0] && strcmp(name, best) >= 0) continue;
        if (archive_variant_at(dir, name)) snprintf(best, cap, "%s", name);
#ifdef _WIN32
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    }
    closedir(d);
#endif
}

/* Moves tc.lib to the next archive for another runtime, after the one it
 * names; 0 when none is left. */
static int archive_next_variant(void) {
    if (!s_lib_first[0]) snprintf(s_lib_first, sizeof(s_lib_first), "%s", tc.lib);
    char first_dir[sizeof(tc.lib)];
    lib_dir_of(s_lib_first, first_dir, sizeof(first_dir));
    char current[256] = "";
    if (strcmp(tc.lib, s_lib_first) != 0) {
        char dir[sizeof(tc.lib)];
        lib_dir_of(tc.lib, dir, sizeof(dir));
        const char* base = dir + strlen(first_dir);
        if (*base == '/' || *base == '\\') base++;
        snprintf(current, sizeof(current), "%s", base);
    }
    char next[256];
    archive_variant_after(first_dir, current, next, sizeof(next));
    if (!next[0]) return 0;
    snprintf(tc.lib, sizeof(tc.lib), "%s/%s/libaether.a", first_dir, next);
    return 1;
}

/* Whether the toolchain carries an archive for another runtime at all. */
static int archive_has_variants(void) {
    char first_dir[sizeof(tc.lib)];
    lib_dir_of(s_lib_first[0] ? s_lib_first : tc.lib, first_dir, sizeof(first_dir));
    char next[256];
    archive_variant_after(first_dir, "", next, sizeof(next));
    return next[0] != '\0';
}

static void archive_crt_check(const char* cc) {
    static char* asked = NULL;   /* the compiler and the archive last asked about */
    static int matches = 1;
    if (!tc.has_lib || !cc || !*cc) return;
    if (!s_lib_first[0]) snprintf(s_lib_first, sizeof(s_lib_first), "%s", tc.lib);
    char* key = ae_strdup_printf("%s\n%s", cc, tc.lib);
    if (!key) return;
    if (asked && strcmp(asked, key) == 0) {
        free(key);
    } else {
        free(asked);
        asked = key;
        matches = 1;
        char name[64] = "";
        int mingw = -1;   /* the record's mingw-w64 major, -1 when there is none */
        unsigned long long built_by = 0;
        cache_crt_record_read(name, sizeof(name), &mingw, &built_by);
        const char* user = get_cflags();
        char ours[100];
        if (mingw >= 0) snprintf(ours, sizeof(ours), "%s mingw-w64 %d", name, mingw);
        else snprintf(ours, sizeof(ours), "%s", name);
        if (name[0] && built_by && !user[0] && built_by == cache_c_compiler_id()) {
            if (tc.verbose)
                fprintf(stderr, "[toolchain] libaether.a is %s; %s built it: the archive is "
                                "linked\n", ours, cc);
            name[0] = '\0';   /* nothing to ask */
        }
        char* hdr_path = name[0] ? ae_path_printf("%s/runtime/aether_crt_id.h", tc.src_root) : NULL;
        char* header = hdr_path ? ae_read_file(hdr_path, NULL) : NULL;
        free(hdr_path);
        char mingw_check[200] = "";
        if (mingw >= 0)
            snprintf(mingw_check, sizeof(mingw_check),
                     "#if !defined(AE_PROBE_ANY) && "
                     "(!defined(AETHER_CRT_MINGW_MAJOR) || AETHER_CRT_MINGW_MAJOR != %d)\n"
                     "#error another mingw-w64 than that of the archive\n#endif\n", mingw);
        char* text = header ? ae_strdup_printf("%s\n#if !defined(AE_PROBE_ANY) && "
                                               "!defined(AETHER_CRT_IS_%s)\n"
                                               "#error another C runtime than that of the archive\n"
                                               "#endif\n%sextern int ae_crt_probe;\n"
                                               "int ae_crt_probe;\n",
                                               header, name, mingw_check)
                            : NULL;
        /* With the build's own cflags, on the probe and on its control
         * alike: `-mcrtdll=ucrt`, `--target` or `--sysroot` in them change
         * the C runtime the compiler builds against, so the question asked
         * without them is about another one. They are part of the question,
         * so of the remembered answer too. */
        char* flags = user[0] ? ae_strdup_printf(" %s", user) : ae_strdup_printf("%s", "");
        int told = text && flags ? cc_probe_takes(cc, flags, "", "ae_crt_probe", text) : -1;
        /* For the next build's cache key (ae_runtime_from_source), whatever
         * the answer: a compiler that could not be asked links the archive,
         * and that is the decision this build made. Left out, every warm hit
         * had its key find the compiler and ask it again, the probe and its
         * control in both forms, four compiler starts. The build itself
         * still asks it (cc_probe_takes remembers no such answer), and what
         * it is told then replaces what was remembered. */
        if (name[0]) cache_crt_decision_put(told == 0);
        if (told == 0) {
            matches = 0;
            if (tc.verbose) {
                char theirs[128]; /* crt_name_of: a name of 63 and a major of 31 */
                crt_name_of(cc, flags, header, theirs, sizeof(theirs));
                /* What follows (#4013): another runtime's archive when
                 * the toolchain has one after this, else the source. */
                char was[sizeof(tc.lib)];
                snprintf(was, sizeof(was), "%s", tc.lib);
                int another = archive_next_variant();
                snprintf(tc.lib, sizeof(tc.lib), "%s", was);
                fprintf(stderr, "[toolchain] libaether.a is %s; %s targets %s: %s\n",
                        ours, cc, theirs[0] ? theirs : "another C runtime",
                        another ? "not linked" : "the runtime is compiled from source");
            }
        } else if (tc.verbose && text) {
            /* Said either way, so a log tells a match from a compiler that
             * could not be asked. */
            if (told == 1)
                fprintf(stderr, "[toolchain] libaether.a is %s; %s targets the same: the "
                                "archive is linked\n", ours, cc);
            else
                fprintf(stderr, "[toolchain] libaether.a is %s; %s could not be asked which C "
                                "runtime it targets: the archive is linked\n", ours, cc);
        }
        free(flags);
        free(text);
        free(header);
    }
    if (!matches) {
        if (archive_next_variant()) {
            if (tc.verbose)
                fprintf(stderr, "[toolchain] another C runtime's archive: %s\n", tc.lib);
            archive_crt_check(cc);
            return;
        }
        snprintf(tc.lib, sizeof(tc.lib), "%s", s_lib_first);
        tc.has_lib = false;
        g_crt_refused = 1;
    }
}

#ifndef _WIN32
/* The C compiler a POSIX build drives (build_gcc_cmd chooses it the same
 * way, and says why): $AE_CC, then $CC, else gcc, else cc; NULL for none.
 * For `ae cflags`, which names no compiler of its own. */
static const char* posix_driven_cc(void) {
    const char* cc = c_backend_env_override();
    if (cc) return cc;
    if (system("command -v gcc >/dev/null 2>&1") == 0) return "gcc";
    if (system("command -v cc >/dev/null 2>&1") == 0) return "cc";
    return NULL;
}
#endif

// --------------------------------------------------------------------------
// Windows: auto-install bundled GCC (WinLibs) if none found on PATH
// --------------------------------------------------------------------------
#ifdef _WIN32

// Pinned WinLibs release: GCC 14.2.0 UCRT, x86-64, no LLVM (~250 MB).
// Update WINLIBS_TAG, WINLIBS_ZIP and WINLIBS_SHA256 together when upgrading.
//
// UCRT, while the Windows releases' libaether.a is msvcrt (MSYS2 MINGW64):
// ae compiles the runtime from source for it (archive_crt_check, #3813). The
// msvcrt build of this GCC gets the same, for its mingw-w64 (12) against the
// archive's (15); its import library has no _strtof_l, which failed that
// link until the runtime stopped calling it on msvcrt (#3818).
//
// WINLIBS_SHA256 is the .sha256 WinLibs publishes beside the zip, pinned
// here and checked in-process before the zip is opened: the compiler it
// holds builds every program on this machine.
#define WINLIBS_TAG "14.2.0posix-12.0.0-ucrt-r3"
#define WINLIBS_ZIP "winlibs-x86_64-posix-seh-gcc-14.2.0-mingw-w64ucrt-12.0.0-r3.zip"
#define WINLIBS_SHA256 "88868d745b807f083a117ff69348d8bc021ad7389aa503379dbed1866efcaeb9"
#define WINLIBS_URL \
    "https://github.com/brechtsanders/winlibs_mingw/releases/download/" \
    WINLIBS_TAG "/" WINLIBS_ZIP

static char s_gcc_bin[1100] = "gcc";  // path to gcc; updated by ensure_gcc_windows()
static bool s_gcc_ready      = false; // set after first successful check
/* How a command line names the C compiler (#2545): the program, quoted (its
 * path may hold spaces), then the flags an $AE_CC / $CC override carries
 * after it, as the POSIX build line has them. Quoting the whole override
 * made `cc -Werror=...` one program name nothing could start. Set when
 * ensure_gcc_windows succeeds. */
static char* s_gcc_cmd = NULL;

static bool gcc_ready(const char* flags) {
    free(s_gcc_cmd);
    s_gcc_cmd = ae_strdup_printf("\"%s\"%s", s_gcc_bin, flags);
    if (!s_gcc_cmd) {
        fprintf(stderr, "Error: out of memory naming the C compiler\n");
        return false;
    }
    s_gcc_ready = true;
    return true;
}

// Checks PATH, then ~/.aether/tools/, then, when may_download, downloads
// WinLibs. Returns true when gcc is usable; false means the user must
// intervene, or, without may_download, that no gcc is installed.
static bool find_gcc_windows(bool may_download) {
    if (s_gcc_ready) return true;

    // 0. Explicit $AE_CC / $CC override wins over PATH and the WinLibs
    //    auto-download: the user picked the C-backend compiler, so trust it.
    const char* ov = c_backend_env_override();
    if (ov) {
        /* Pre-flight it, as the POSIX branch already does. Trusting the
         * override unconditionally meant a compiler that is named but
         * absent surfaced only as a failed spawn much later, with the
         * build's own "Build failed." over the top of it; POSIX said
         * plainly that the compiler was not found. Same message on both
         * now. The value may carry flags ("gcc -m32"), so only its first
         * token is a program name, and the rest follows it on every
         * command (#2545). */
        size_t n = strcspn(ov, " \t");
        if (n >= sizeof(s_gcc_bin)) {
            fprintf(stderr, "Error: C compiler '%.*s' (from $%s) not found.\n", (int)n, ov,
                    (getenv("AE_CC") && *getenv("AE_CC")) ? "AE_CC" : "CC");
            return false;
        }
        snprintf(s_gcc_bin, sizeof(s_gcc_bin), "%.*s", (int)n, ov);
        /* A bare name is looked up on PATH; a path is checked where it
         * points, because `where` searches PATH and would not find it. */
        int ok;
        if (strchr(s_gcc_bin, '/') || strchr(s_gcc_bin, '\\')) {
            ok = _access(s_gcc_bin, 0) == 0;
        } else {
            ok = win_find_prog(s_gcc_bin) >= 0;
        }
        if (!ok) {
            fprintf(stderr, "Error: C compiler '%s' (from $%s) not found.\n",
                    s_gcc_bin, (getenv("AE_CC") && *getenv("AE_CC")) ? "AE_CC" : "CC");
            snprintf(s_gcc_bin, sizeof(s_gcc_bin), "gcc");
            return false;
        }
        return gcc_ready(ov + n);
    }

    // 1. Already on PATH? Looked for, not run: `gcc --version` through
    //    cmd.exe also fails when cmd.exe or gcc cannot start, as when the
    //    console goes away under it, and a gcc that is there was then
    //    downloaded.
    if (win_find_prog("gcc") >= 0) return gcc_ready("");

    // 2. Already installed to ~/.aether/tools/ from a previous run?
    const char* home  = get_home_dir();
    /* tools_bin/tools_gcc derive from tools_dir plus a fixed suffix;
     * sized a tier up so gcc's -Wformat-truncation heuristic (which
     * assumes the %s can fill its whole source buffer) stays quiet. */
    char tools_dir[1024], tools_bin[1100], tools_gcc[1100];
    snprintf(tools_dir, sizeof(tools_dir), "%s\\.aether\\tools",           home);
    snprintf(tools_bin, sizeof(tools_bin), "%s\\mingw64\\bin",             tools_dir);
    snprintf(tools_gcc, sizeof(tools_gcc), "%s\\mingw64\\bin\\gcc.exe",    tools_dir);

    struct stat st;
    if (stat(tools_gcc, &st) == 0) goto found;
    if (!may_download) return false;

    // 3. Auto-download (one-time, ~250 MB).
    printf("[ae] GCC not found. Downloading MinGW-w64 GCC (~250 MB) -- one-time setup...\n");
    fflush(stdout);

    mkdirs(tools_dir);  // Create ~/.aether/tools/ (and parents)

    // Write a tiny PowerShell script to avoid shell-quoting nightmares.
    char ps_path[1100], zip_path[1100];
    snprintf(ps_path,  sizeof(ps_path),  "%s\\install_gcc.ps1", tools_dir);
    snprintf(zip_path, sizeof(zip_path), "%s\\mingw.zip",        tools_dir);

    FILE* ps = fopen(ps_path, "w");
    if (!ps) {
        fprintf(stderr, "[ae] Cannot write installer script to %s\n", tools_dir);
        goto fail;
    }
    fprintf(ps,
        "$ProgressPreference = 'SilentlyContinue'\n"
        "$ErrorActionPreference = 'Stop'\n"
        "Write-Host '[ae] Downloading GCC...'\n"
        "Invoke-WebRequest -Uri '%s' -OutFile '%s'\n",
        WINLIBS_URL, zip_path);
    fclose(ps);

    {
        char run_ps[2048];
        snprintf(run_ps, sizeof(run_ps),
            AE_POWERSHELL_FILE " \"%s\"", ps_path);
        int ret = system(run_ps);
        remove(ps_path);
        if (ret != 0) goto fail;
    }
    /* The pinned digest, before anything is unpacked (see WINLIBS_SHA256). */
    {
        char got_hex[65] = "";
        if (ae_sha256_file_hex(zip_path, got_hex) != 0 || strcmp(got_hex, WINLIBS_SHA256) != 0) {
            fprintf(stderr, "[ae] %s does not have the pinned SHA-256 (got %s, want %s); "
                            "not installing it.\n",
                    WINLIBS_ZIP, got_hex[0] ? got_hex : "none", WINLIBS_SHA256);
            remove(zip_path);
            goto fail;
        }
    }
    ps = fopen(ps_path, "w");
    if (!ps) {
        fprintf(stderr, "[ae] Cannot write installer script to %s\n", tools_dir);
        remove(zip_path);
        goto fail;
    }
    fprintf(ps,
        "$ProgressPreference = 'SilentlyContinue'\n"
        /* A step that fails ends the script with an error (#4013): it went
         * on, and said the compiler was ready after an extraction that had
         * failed. */
        "$ErrorActionPreference = 'Stop'\n"
        "Write-Host '[ae] Extracting...'\n"
        /* Unpacked beside it and renamed into place once whole: unpacked
         * in place, an extraction cut short left a bin\gcc.exe that every
         * later build took for an installed compiler. A mingw64 there
         * without its gcc.exe (this function is here because there is
         * none) is such a remnant. */
        "$stage = '%s\\mingw64.part'\n"
        "try {\n"
        "  if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }\n"
        "  Expand-Archive -Path '%s' -DestinationPath $stage -Force\n"
        "  if (Test-Path '%s\\mingw64') { Remove-Item '%s\\mingw64' -Recurse -Force }\n"
        "  Move-Item (Join-Path $stage 'mingw64') '%s\\mingw64'\n"
        "} finally {\n"
        "  Remove-Item -Path '%s' -Force -ErrorAction SilentlyContinue\n"
        "  if (Test-Path $stage) { Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue }\n"
        "}\n"
        "Write-Host '[ae] GCC ready.'\n",
        tools_dir, zip_path, tools_dir, tools_dir, tools_dir, zip_path);
    fclose(ps);
    {
        char run_ps[2048];
        snprintf(run_ps, sizeof(run_ps),
            AE_POWERSHELL_FILE " \"%s\"", ps_path);
        int ret = system(run_ps);
        remove(ps_path);
        if (ret != 0 || stat(tools_gcc, &st) != 0) goto fail;
    }

found:
    // Add bundled bin dir to PATH for this process so gcc is found by name too.
    {
        char cur[8192] = "", updated[9400];
        GetEnvironmentVariableA("PATH", cur, sizeof(cur));
        snprintf(updated, sizeof(updated), "%s;%s", tools_bin, cur);
        SetEnvironmentVariableA("PATH", updated);
    }
    snprintf(s_gcc_bin, sizeof(s_gcc_bin), "%s", tools_gcc);
    return gcc_ready("");

fail:
    fprintf(stderr, "[ae] GCC auto-install failed. Install it manually:\n");
    fprintf(stderr, "[ae]   Option A: WinLibs (easiest), https://winlibs.com\n");
    fprintf(stderr, "[ae]             Extract the zip, add the bin\\ folder to PATH.\n");
    fprintf(stderr, "[ae]   Option B: MSYS2, https://www.msys2.org\n");
    fprintf(stderr, "[ae]             pacman -S mingw-w64-x86_64-gcc\n");
    return false;
}

static bool ensure_gcc_windows(void) { return find_gcc_windows(true); }

/* #2476: the assembler flag that keeps AVX code from faulting on the Win64
 * stack, or "" when the assembler does not take it.
 *
 * Win64 only guarantees 16-byte stack alignment and GCC does not realign the
 * stack for 32-byte values (GCC bug 54412), yet it still spills 256-bit
 * temporaries with the aligned moves vmovaps / vmovdqa. When the slot lands
 * on an address that is 16 but not 32 aligned, the move faults: an `f32x8`
 * kernel built with -mavx2 segfaulted under MinGW GCC 15. binutils 2.38 and
 * later can encode every aligned vector move as its unaligned twin
 * (-muse-unaligned-vector-move), which runs at the same speed on aligned
 * data on any AVX processor and does not fault on the rest, so the fix does
 * not depend on which GCC is installed or on how a given kernel spills.
 *
 * Every build gets it, not only one whose cflags enable AVX (#3023): a
 * module imported at @target("avx2") (#2607) is AVX code in a build with no
 * -m flag at all, and on data that is aligned an unaligned move costs what
 * the aligned one does, so a build with no AVX loses nothing. The assembler
 * of `cc` is asked once per process whether it takes the option (Clang's own
 * does not, and Clang realigns the stack). When it does not, a build whose
 * cflags enable AVX with a GCC is warned: the compiler is asked whether
 * __AVX__ is defined under them (which settles -march=native, -mfma, a later
 * -mno-avx and the like), only when they carry a -m option at all. */
static const char* win_avx_stack_flags(const char* cc, const char* user_cflags) {
    static int done = 0;
    static const char* flags = "";
    if (done) return flags;
    done = 1;

    /* #3600: an assembler that takes the option is remembered, per compiler
     * and per assembler beside it (binutils updates on its own), so a build
     * does not assemble a probe first. A refusal is asked again by each
     * build, so the binutils that brings the option is noticed at once; so
     * is everything when no assembler sits beside the compiler. */
    char as_id[1400];
    char memo_what[1500] = "";
    if (cache_file_beside_program(cc, "as.exe", as_id, sizeof(as_id)))
        snprintf(memo_what, sizeof(memo_what), "-Wa,-muse-unaligned-vector-move %s", as_id);
    if (memo_what[0] && cache_probe_memo_get(cc, memo_what) == 1) {
        flags = " -Wa,-muse-unaligned-vector-move";
        return flags;
    }

    char probe_c[1100], probe_out[1100], probe_o[1100], cmd[4096];
    /* Compiled and read back: in the private temp directory (#3745). */
    if (!ae_private_temp_path(probe_c, sizeof(probe_c), "ae_avx_probe.c") ||
        !ae_private_temp_path(probe_out, sizeof(probe_out), "ae_avx_probe.txt") ||
        !ae_private_temp_path(probe_o, sizeof(probe_o), "ae_avx_probe.o")) return flags;
    FILE* f = fopen(probe_c, "w");
    if (!f) return flags;
    fclose(f);
    snprintf(cmd, sizeof(cmd),
             "%s -Wa,-muse-unaligned-vector-move -c \"%s\" -o \"%s\"",
             cc, probe_c, probe_o);
    if (run_cmd_quiet(cmd) == 0) {
        flags = " -Wa,-muse-unaligned-vector-move";
        if (memo_what[0]) cache_probe_memo_put(cc, memo_what, 1);
    } else {
        int selects_isa = 0;
        for (const char* p = user_cflags; p && *p && !selects_isa; p++) {
            if ((p == user_cflags || p[-1] == ' ' || p[-1] == '\t') &&
                p[0] == '-' && p[1] == 'm') selects_isa = 1;
        }
        int avx = 0, is_clang = 0;
        /* The cflags are the user's, of any length (#2534). */
        char* define_cmd = selects_isa
            ? ae_strdup_printf("%s %s -dM -E \"%s\" -o \"%s\"",
                               cc, user_cflags, probe_c, probe_out)
            : NULL;
        if (define_cmd && run_cmd_quiet(define_cmd) == 0) {
            FILE* m = fopen(probe_out, "r");
            char line[512];
            while (m && fgets(line, sizeof(line), m)) {
                if (strncmp(line, "#define __AVX__ ", 16) == 0) avx = 1;
                if (strncmp(line, "#define __clang__ ", 18) == 0) is_clang = 1;
            }
            if (m) fclose(m);
        }
        free(define_cmd);
        if (avx && !is_clang) {
            fprintf(stderr,
                    "warning: AVX is enabled, but this assembler does not take "
                    "-muse-unaligned-vector-move (binutils 2.38 or later).\n"
                    "         GCC on Windows can spill 256-bit values with aligned "
                    "moves to a 16-byte-aligned stack, which faults (GCC bug 54412).\n");
        }
    }
    remove(probe_c);
    remove(probe_out);
    remove(probe_o);
    return flags;
}

#endif // _WIN32

// Get cflags from aether.toml [build] section, `${AETHER_*}` expanded as for
// link_flags; every compile applies them (`ae build`, `ae run`, `ae test`).
// Returns empty string if not found or no aether.toml
bool ae_build_size_mode(void) { return g_size; }

/* The file name a library is given once it is linked, where that is not
 * the name it is linked under (`ae build --namespace`); NULL otherwise. */
static const char* g_lib_file_name = NULL;

/* The flag that names an ELF library by its file name, ending in a space.
 * Without a name of its own, a program linked against the library by path
 * records that path, and does not start once the library is anywhere else,
 * whatever LD_LIBRARY_PATH says. Nothing for a name a flag cannot carry (a
 * comma ends one), nor on Windows, whose DLLs are named otherwise. */
static const char* ae_soname_flag(const char* out_file) {
#ifdef _WIN32
    (void)out_file;
    return "";
#else
    static char* flag = NULL;
    const char* name = ae_library_soname(out_file);
    if (!name) return "";
    free(flag);
    flag = ae_path_printf("\"-Wl,-soname,%s\" ", name);
    return flag;
#endif
}

const char* ae_library_soname(const char* out_file) {
    const char* name = g_lib_file_name ? g_lib_file_name : out_file;
    for (const char* p = name; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    return *name && !strpbrk(name, ",\"$`") ? name : NULL;
}

/* --stack-check's own C flag. The C compiler makes a loop of a recursion
 * whose call comes last (`return f(n + 1)`, `return 1 + f(n + 1)`, two
 * functions that call each other), and one without end then never uses up
 * the stack the check reads. */
const char* ae_stack_check_cflags(void) {
    return g_stack_check ? " -fno-optimize-sibling-calls" : "";
}

/* `flags` (owned, may be NULL) with the environment variable `env_name`'s
 * value appended after a space when it is set and not empty: the manifest's
 * flags first, the environment's after, so a one-off build can add to a
 * project's flags (`AETHER_CFLAGS_EXTRA="-fsanitize=address -g"`) without
 * editing aether.toml. Returns the (re)allocated string, or `flags` as it
 * was when there is nothing to add or no memory. */
static char* ae_flags_with_env(char* flags, const char* env_name, const char* what) {
    const char* extra = getenv(env_name);
    if (!extra || !extra[0]) return flags;
    char* both = flags && flags[0] ? ae_strdup_printf("%s %s", flags, extra)
                                   : ae_strdup_printf("%s", extra);
    if (!both) {
        fprintf(stderr, "ae: out of memory adding %s to the %s\n", env_name, what);
        return flags;
    }
    free(flags);
    return both;
}

/* Every compile also takes AETHER_CFLAGS_EXTRA from the environment, after
 * the manifest's cflags (ae_flags_with_env). It is what the ASan probes in
 * tests/integration (closure_*_no_uaf) set; nothing read it, so they built
 * uninstrumented and an ASan report could never appear. */
const char* get_cflags(void) {
    /* Read once and kept for the process: every compile asks. */
    static char* flags = NULL;
    static bool checked = false;

    if (checked) return flags ? flags : "";
    checked = true;

    if (path_exists(ae_manifest_path())) {
        TomlDocument* doc = toml_parse_file(ae_manifest_path());
        if (doc) {
            const char* val = toml_get_value(doc, "build", "cflags");
            if (val && !(flags = expand_env_vars(val))) {
                fprintf(stderr, "ae: out of memory reading aether.toml [build] cflags\n");
            }
            toml_free_document(doc);
        }
    }
    flags = ae_flags_with_env(flags, "AETHER_CFLAGS_EXTRA", "C flags");
    return flags ? flags : "";
}

// Get extra_sources for the [[bin]] entry whose path matches ae_file.
// Writes space-separated C source paths into out[out_size].
//
// Handles both single-line and multi-line array forms:
//
//     extra_sources = ["a.c", "b.c", "c.c"]
//
//     extra_sources = [
//         "a.c",
//         "b.c",
//         "c.c"
//     ]
//
// Continuation lines are the only way to stay readable past ~30
// filenames; before multi-line was supported, downstream projects
// would squash everything onto one line and hit the assembly
// buffer limit (v0.85 / the "tail entries dropped" fix).
//
// Returns 0 on clean fill, 1 if the `out` buffer was too small and at
// least one filename was dropped. The caller refuses the build then
// (merge_toml_extra_sources): the link would fail on the dropped file's
// symbols, and that error would not point at extra_sources as the
// culprit ("ae/.../handler_copy_generat", a path cut short, was the
// real-world symptom that prompted this signature change).
// Walk up from the current working directory looking for an
// `aether.toml`. If found in some ancestor directory `D`, chdir
// there and adjust the positional `*file_inout` (when relative) to
// resolve against `D`. Returns 1 on chdir, 0 when nothing was found
// or cwd already has the toml. Closes #280 (2).
//
// The cargo rule: only walk up when there's no toml in cwd. Users
// running `ae build foo.ae` from a subdirectory of a project get
// the project's toml found automatically and `foo.ae` re-resolved
// relative to the project root. Users with no project toml at all
// see no behaviour change.
static int find_bin_path_by_name(const char* bin_name, char* out, size_t out_size);

/* The subdirectory the last walk-up left, relative to the project root
 * ("" when it did not chdir). A relative path the user typed — the source,
 * an --extra file, the -o output — meant "relative to where I am", so each
 * one is re-based through walkup_rebase() after the chdir. Only the source
 * used to be: `ae build ex.ae --extra shim.c -o ex1` from `src/` looked for
 * `<root>/shim.c` ("No such file") and wrote `<root>/ex1`. */
static char g_walkup_sub[1024] = "";

/* #3181: the directory the command was typed in, absolute, once it has
 * entered a project somewhere else (a walk-up, or `ae run|build <dir>`);
 * "" while it is still there. `ae run` goes back to it before the program
 * starts, and a path typed relative to it that cannot be spelt from the
 * project root (the project was named, not walked up to) is re-based onto
 * it. */
static char g_entered_from[1024] = "";

/* `path` as typed before entering the project, re-based onto the project
 * root: through the subdirectory a walk-up left, or onto the directory the
 * command was typed in. Returns `path` itself when the command did not move
 * or the path is absolute; otherwise a copy from a small ring of buffers
 * (four live values at a time, enough for one command's arguments). */
static const char* walkup_rebase(const char* path) {
    if (!path || path_is_absolute_any(path)) return path;
    const char* base = g_walkup_sub[0] ? g_walkup_sub : g_entered_from;
    if (!base[0]) return path;
    static char ring[4][2048];
    static int slot = 0;
    char* out = ring[slot];
    slot = (slot + 1) % 4;
    snprintf(out, sizeof(ring[0]), "%s/%s", base, path);
    return out;
}

static void ae_set_env(const char* name, const char* value);
static void ae_unset_env(const char* name);

/* An environment variable holding a path, or a list of them, with each
 * relative entry re-based onto where the command was typed: the user set
 * it there. A relative AETHER_CACHE_DIR became a cache inside the project
 * once the command entered it, and a relative AETHER_LIB_DIR searched the
 * project's directories instead of the ones named. */
static void rebase_env_paths(const char* var, int is_list) {
    const char* v = getenv(var);
    if (!v || !v[0] || !g_entered_from[0]) return;
    char sep[2] = { AETHER_LIB_PATH_SEP_CHAR, '\0' };
    char* out = ae_path_printf("%s", "");
    int changed = 0;
    const char* cur = v;
    while (1) {
        const char* next = is_list ? strchr(cur, AETHER_LIB_PATH_SEP_CHAR) : NULL;
        size_t len = next ? (size_t)(next - cur) : strlen(cur);
        char* entry = ae_path_printf("%.*s", (int)len, cur);
        if (entry[0] && !path_is_absolute_any(entry)) {
            ae_path_appendf(&out, "%s%s/%s", out[0] ? sep : "", g_entered_from, entry);
            changed = 1;
        } else if (entry[0]) {
            ae_path_appendf(&out, "%s%s", out[0] ? sep : "", entry);
        }
        free(entry);
        if (!next) break;
        cur = next + 1;
    }
    if (changed) ae_set_env(var, out);
    free(out);
}

/* Remember where the command was typed, before a chdir into a project, and
 * keep the environment's relative paths meaning what they meant there. */
static void remember_entered_from(void) {
    if (g_entered_from[0]) return;
    if (!getcwd(g_entered_from, sizeof(g_entered_from))) {
        g_entered_from[0] = '\0';
        return;
    }
    for (char* q = g_entered_from; *q; q++) if (*q == '\\') *q = '/';
    rebase_env_paths("AETHER_CACHE_DIR", 0);
    rebase_env_paths("AETHER_LIB_DIR", 1);
    /* The compiler runs from the project root; its diagnostics name each
     * file from where the command was typed (#3215: `sub/bad.ae` was no
     * path the user could open from sub/). */
    ae_set_env("AETHER_DISPLAY_FROM", g_entered_from);
}

/* #3181: enter the project directory named on the command line (`ae run
 * <dir>`, `ae build <dir>`), so its imports, manifest and extra sources
 * resolve exactly as when the command is typed there: a module in its lib/
 * or src/, its [dependencies], its [build] defines. Only the source was
 * pointed into the directory before, and the compile, still in the caller's
 * directory, searched the caller's lib/ and src/ and never the project's.
 * Returns 0 when it entered, -1 (having said why) when it could not. */
static int enter_named_project(const char* dir) {
    remember_entered_from();
    if (chdir(dir) != 0) {
        fprintf(stderr, "Error: cannot enter the project directory '%s': %s\n", dir, strerror(errno));
        return -1;
    }
    /* From here the manifest, if the project has one, is in the cwd. */
    g_manifest_located = 0;
    g_walkup_sub[0] = '\0';
    return 0;
}

/* The --lib directories typed relative to where the command was typed,
 * re-based like the other typed paths once the command has entered a
 * project, onto that directory itself: an absolute path stays right
 * wherever a later step stands. Called right after entering and before
 * [dependencies] add theirs, which are the manifest's own and already right
 * from the project root. */
static void rebase_typed_lib_dirs(void) {
    if (!g_entered_from[0]) return;
    for (int i = 0; i < tc.lib_dir_count; i++) {
        if (path_is_absolute_any(tc.lib_dirs[i])) continue;
        char* moved = ae_path_printf("%s/%s", g_entered_from, tc.lib_dirs[i]);
        if (!moved) {
            fprintf(stderr, "Error: out of memory re-basing the --lib directory '%s'\n", tc.lib_dirs[i]);
            exit(1);
        }
        char* norm = aether_lib_path_normalize(moved);
        free(moved);
        if (!norm) {
            fprintf(stderr, "Error: out of memory re-basing the --lib directory '%s'\n", tc.lib_dirs[i]);
            exit(1);
        }
        free(tc.lib_dirs[i]);
        tc.lib_dirs[i] = norm;
    }
}

/* Back to the directory the command was typed in (#3181): `ae run` compiles
 * from the project root and runs the program where the user stands, so a
 * program reading ./data.txt reads the caller's (#2148). `path` (the binary
 * about to run, `size` bytes of room) is made absolute first when it is
 * relative to the project root, as a relative AETHER_CACHE_DIR makes it. */
static void leave_project_keeping(char* path, size_t size) {
    if (!g_entered_from[0]) return;
    ae_unset_env("AETHER_DISPLAY_FROM");   /* the compiler's, not the program's */
    if (path && path[0] && !path_is_absolute_any(path)) {
        char root[1024];
        if (getcwd(root, sizeof(root))) {
            char* abs = ae_path_printf("%s/%s", root, path);
            if (abs && strlen(abs) < size) snprintf(path, size, "%s", abs);
            free(abs);
        }
    }
    if (chdir(g_entered_from) != 0) {
        fprintf(stderr, "warning: cannot return to '%s': %s\n", g_entered_from, strerror(errno));
    }
}

static int find_and_chdir_to_aether_toml(const char** file_inout) {
    g_walkup_sub[0] = '\0';
    char dir[1024], sub[1024];
    if (!manifest_walk_up(dir, sizeof(dir), sub, sizeof(sub))) return 0;
    remember_entered_from();
    if (chdir(dir) != 0) return 0;
    /* The cwd changed: whatever the no-chdir readers located is stale, and
     * from here the manifest is simply in the cwd. */
    g_manifest_located = 0;
    snprintf(g_walkup_sub, sizeof(g_walkup_sub), "%s", sub);
    if (file_inout && *file_inout) {
        const char* f = *file_inout;
        /* #1905: the positional may be a [[bin]] NAME rather than a
         * path, and a name must not be rebased. `ae build widget`
         * from a subdirectory became `sub/widget`, which is not a
         * file, so it failed with "File not found: sub/widget" while
         * the identical command from the project root worked. The
         * manifest is in the directory we just chdir'd to, so the
         * name resolves here. */
        char bin_probe[1024];
        int names_a_bin = find_bin_path_by_name(f, bin_probe, sizeof(bin_probe));
        if (!names_a_bin && f[0] != '/' && f[0] != '\\' && g_walkup_sub[0]) {
            /* relative — splice the subdir we walked out of */
            static char rebased[1024];
            snprintf(rebased, sizeof(rebased), "%s/%s", g_walkup_sub, f);
            /* Only when it lands on something. Otherwise keep what
             * the user typed, so a typo is reported as the word
             * they wrote rather than as a path they never
             * mentioned. */
            if (path_exists(rebased)) *file_inout = rebased;
        }
    }
    return 1;
}

// Look up a [[bin]] entry by `name = "..."`. If found, copy its
// `path = "..."` value into `out` and return 1. Returns 0 when no
// aether.toml exists in cwd, or when no [[bin]] matches the name.
//
// Lets users invoke `ae build <bin-name>` instead of having to type
// the underlying file path. Closes #280 (1).
static int find_bin_path_by_name(const char* bin_name, char* out, size_t out_size) {
    out[0] = '\0';
    if (!bin_name || !path_exists(ae_manifest_path())) return 0;

    FILE* f = fopen(ae_manifest_path(), "r");
    if (!f) return 0;

    /* Whole lines (#2536), as get_extra_sources_for_bin reads the same
     * file: a long line in a [[bin]] read in pieces could start a piece
     * that looks like a key or a section. */
    char* line = NULL;
    size_t line_cap = 0;
    int in_bin = 0;
    int matched_name = 0;
    int found = 0;
    int got;

    while ((got = ae_read_line(f, &line, &line_cap)) > 0) {
        char* s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t ln = strlen(s);
        while (ln > 0 && (s[ln-1] == '\n' || s[ln-1] == '\r' || s[ln-1] == ' ')) s[--ln] = '\0';
        if (!s[0] || s[0] == '#') continue;

        if (strncmp(s, "[[bin]]", 7) == 0) {
            in_bin = 1;
            matched_name = 0;
            continue;
        }
        if (s[0] == '[' && s[1] != '[') {
            in_bin = 0;
            matched_name = 0;
            continue;
        }
        if (!in_bin) continue;

        if (strncmp(s, "name", 4) == 0 && strchr(s, '=')) {
            char* eq = strchr(s, '=') + 1;
            while (*eq == ' ') eq++;
            if (*eq == '"') eq++;
            char* end = strrchr(eq, '"');
            if (end) *end = '\0';
            if (strcmp(eq, bin_name) == 0) matched_name = 1;
            continue;
        }
        if (matched_name && strncmp(s, "path", 4) == 0 && strchr(s, '=')) {
            char* eq = strchr(s, '=') + 1;
            while (*eq == ' ') eq++;
            if (*eq == '"') eq++;
            char* end = strrchr(eq, '"');
            if (end) *end = '\0';
            /* The manifest states the path relative to itself. */
            char rel[1024];
            snprintf(out, out_size, "%s", manifest_relative(eq, rel, sizeof(rel)));
            found = 1;
            break;
        }
    }
    free(line);
    fclose(f);
    if (got < 0) fprintf(stderr, "Error: out of memory reading %s\n", ae_manifest_path());
    return found;
}

static int get_extra_sources_for_bin(const char* ae_file, char* out, size_t out_size) {
    out[0] = '\0';
    if (!ae_file || !path_exists(ae_manifest_path())) return 0;

    FILE* f = fopen(ae_manifest_path(), "r");
    if (!f) return 0;
    /* "app.ae" typed in src/ is the manifest's "src/app.ae". */
    char spelled[1200];
    ae_file = manifest_spelling(ae_file, spelled, sizeof(spelled));

    int truncated = 0;

    // Whole lines, however many extra_sources sit on one: `extra_sources =
    // ["a.c", "b.c", ..., "zz.c"]`. fgets into a fixed buffer (1 KiB, then
    // 8 KiB) cut such a line at the boundary; when the cut fell inside a
    // quoted name, that entry was lost and `", "` read as a file (#2536),
    // with no warning, just "undefined reference to ..." at link time.
    char* line = NULL;
    size_t line_cap = 0;
    int got;
    int in_bin = 0;
    int matched = 0;

    while ((got = ae_read_line(f, &line, &line_cap)) > 0) {
        char* s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t ln = strlen(s);
        while (ln > 0 && (s[ln-1] == '\n' || s[ln-1] == '\r' || s[ln-1] == ' ')) s[--ln] = '\0';
        if (!s[0] || s[0] == '#') continue;

        // [[bin]] section marker
        if (strncmp(s, "[[bin]]", 7) == 0) {
            in_bin = 1;
            matched = 0;
            continue;
        }

        // Other section resets context
        if (s[0] == '[' && s[1] != '[') {
            in_bin = 0;
            matched = 0;
            continue;
        }

        if (!in_bin) continue;

        // path = "..." — check if this bin entry matches ae_file
        if (strncmp(s, "path", 4) == 0 && strchr(s, '=')) {
            char* eq = strchr(s, '=') + 1;
            while (*eq == ' ') eq++;
            if (*eq == '"') eq++;
            char* end = strrchr(eq, '"');
            if (end) *end = '\0';
            // Normalize: strip leading "./"
            const char* aef = ae_file;
            if (aef[0] == '.' && aef[1] == '/') aef += 2;
            if (eq[0] == '.' && eq[1] == '/') eq += 2;
            // Match if aef == eq, or aef ends with "/<eq>" (handles
            // absolute and cwd-relative invocations of the same file).
            // The strict `alen > vlen` is required: with `alen == vlen`
            // and strings unequal, `aef[alen - vlen - 1]` underflows to
            // `aef[-1]` (size_t arithmetic wraps), which is an OOB read.
            size_t vlen = strlen(eq);
            size_t alen = strlen(aef);
            if (strcmp(aef, eq) == 0 ||
                (alen > vlen && aef[alen - vlen - 1] == '/' &&
                 strcmp(aef + alen - vlen, eq) == 0)) {
                matched = 1;
            }
            continue;
        }

        // extra_sources = ["a.c", "b.c"] in a matched [[bin]]. Accepts
        // both single-line arrays and multi-line arrays:
        //
        //   extra_sources = [
        //       "a.c",
        //       "b.c",
        //       "c.c"
        //   ]
        //
        // The parser is permissive: it ignores whitespace and commas
        // and keeps scanning lines until it finds the closing `]`. A
        // closing `]` in a quoted string would trip this, but that's
        // not a legitimate filename character anyway.
        if (matched && strncmp(s, "extra_sources", 13) == 0 && strchr(s, '=')) {
            char* eq = strchr(s, '=') + 1;
            while (*eq == ' ') eq++;
            if (*eq != '[') continue;
            eq++; // skip '['

            // Line-by-line loop. `frag` is the remaining unparsed
            // portion of the current line. We walk entries until we
            // hit the closing `]`; when we reach end-of-fragment
            // without finding it, we read the next line and keep
            // going. Continuation lines get the same whitespace +
            // comment strip as the outer loop.
            char* frag = eq;
            int closed = 0;
            int overflowed = 0;
            while (!closed) {
                // Consume entries in `frag` until `]` or end.
                while (*frag && *frag != ']') {
                    while (*frag == ' ' || *frag == ',' || *frag == '\t') frag++;
                    if (*frag == ']' || !*frag) break;
                    if (*frag == '"') {
                        frag++;
                        char* end = strchr(frag, '"');
                        if (!end) break;   // malformed — bail out
                        *end = '\0';
                        char rel[1024];
                        if (!extras_append(out, out_size, manifest_relative(frag, rel, sizeof(rel)))) {
                            truncated = 1;
                            overflowed = 1;
                            break;
                        }
                        frag = end + 1;
                    } else {
                        frag++;
                    }
                }
                if (*frag == ']' || overflowed) {
                    closed = 1;
                    break;
                }
                // Continuation: pull the next line. `s`, `eq` and `frag`
                // pointed into the old one, which the read may move.
                if ((got = ae_read_line(f, &line, &line_cap)) <= 0) {
                    // Malformed TOML — unterminated array at EOF.
                    // Treat as end; don't block the build here.
                    closed = 1;
                    break;
                }
                char* t = line;
                while (*t == ' ' || *t == '\t') t++;
                size_t tln = strlen(t);
                while (tln > 0 && (t[tln-1] == '\n' || t[tln-1] == '\r' || t[tln-1] == ' ')) {
                    t[--tln] = '\0';
                }
                if (!*t || *t == '#') {
                    frag = t;   // empty line / comment: frag is "" so we read again next iter
                    continue;
                }
                frag = t;
            }
            break;
        }
    }
    free(line);
    fclose(f);
    if (got < 0) return -1;
    return truncated;
}

/* The [[bin]] extra_sources of `file`, appended to the --extra list in
 * `extra_files` (cap bytes, the 8 KiB every extras list has). 0, after
 * saying why, when they cannot all be read or do not all fit: a build
 * missing a source the manifest lists fails at the link, far from the
 * cause, and `--extra` past the limit is refused the same way. */
static int merge_toml_extra_sources(const char* file, char* extra_files, size_t cap) {
    char toml_extra[8192] = "";
    int r = get_extra_sources_for_bin(file, toml_extra, sizeof(toml_extra));
    if (r < 0) {
        fprintf(stderr, "Error: out of memory reading %s\n", ae_manifest_path());
        return 0;
    }
    size_t used = strlen(extra_files);
    if (r > 0 || (toml_extra[0] && used + (used ? 1 : 0) + strlen(toml_extra) + 1 > cap)) {
        fprintf(stderr,
            "Error: aether.toml [[bin]] extra_sources for '%s' (with any --extra\n"
            "       files) exceed the %zu-byte source list. Split the array into\n"
            "       fewer, larger shims or report it as a toolchain bug.\n",
            file, cap);
        return 0;
    }
    if (toml_extra[0]) {
        if (used) strcat(extra_files, " ");
        strcat(extra_files, toml_extra);
    }
    return 1;
}

/* Do two paths name the same file? Resolved first, so `./p.c` and `p.c` are
 * not mistaken for different files, and compared case-insensitively on
 * Windows, where they are not. */
static void abs_path_for_compare(const char* path, char* out, size_t outcap) {
#ifdef _WIN32
    if (_fullpath(out, path, outcap)) return;
#else
    char* rp = realpath(path, NULL);
    if (rp) { snprintf(out, outcap, "%s", rp); free(rp); return; }
#endif
    snprintf(out, outcap, "%s", path);
}

static int paths_same(const char* a, const char* b) {
    char ra[2048], rb[2048];
    abs_path_for_compare(a, ra, sizeof(ra));
    abs_path_for_compare(b, rb, sizeof(rb));
#ifdef _WIN32
    for (char* q = ra; *q; q++) *q = (*q == '\\') ? '/' : (char)tolower((unsigned char)*q);
    for (char* q = rb; *q; q++) *q = (*q == '\\') ? '/' : (char)tolower((unsigned char)*q);
#endif
    return strcmp(ra, rb) == 0;
}

/* Would this build write over one of its own inputs?
 *
 * `-o name` puts the generated C at `name.c` and the program at `name`, and
 * either can be a file the caller handed us: `ae build p.ae --extra p.c -o p`
 * wrote generated code over p.c, then failed to link against the source it
 * had just destroyed. Checked before anything is written, and refused rather
 * than worked around, because the two names the caller gave are in conflict
 * and only the caller knows which one they meant. */
/* AE_KEEP_C=1: keep the generated C beside the output as <output>.c (#2885). */
static int keep_generated_c(void) {
    const char* keep_env = getenv("AE_KEEP_C");
    return keep_env && strcmp(keep_env, "1") == 0;
}

static int output_clobbers_input(const char* c_file, const char* exe_file,
                                 const char* ae_file, const char* extras) {
    const char* outs[2] = { c_file, exe_file };
    const char* what[2] = { "generated C", "program" };

    for (int i = 0; i < 2; i++) {
        if (ae_file && paths_same(outs[i], ae_file)) {
            fprintf(stderr, "Error: the %s would be written over the source it "
                            "is built from (%s).\n"
                            "       Pick a different -o name.\n", what[i], ae_file);
            return 1;
        }
        const char* cursor = extras;
        char tok[2048];
        while (extras_next(&cursor, tok, sizeof(tok))) {
            if (!paths_same(outs[i], tok)) continue;
            fprintf(stderr, "Error: the %s would be written over an --extra "
                            "input (%s).\n"
                            "       Pick a different -o name.\n", what[i], tok);
            return 1;
        }
    }
    return 0;
}

// --------------------------------------------------------------------------
// Build GCC/MinGW command for linking an Aether-compiled C file
// Optimisation-and-instrumentation flag fragment for the gcc invocation.
// `optimize` picks -O2 vs -O0 -g; `g_coverage` overrides to -O0 -g and
// adds --coverage (gcc shorthand for -fprofile-arcs -ftest-coverage at
// compile + -lgcov at link). -O0 is load-bearing for coverage: at -O2
// gcc inlines / merges blocks, and the .gcov line attribution gets
// scrambled (a hit on line 7 might show up on line 9).
/* Binary hardening for the programs `ae build` produces (#1646).
 *
 * A build that asks for nothing inherits whatever the platform toolchain
 * happens to default to, which on a measured Linux/gcc was partial RELRO, no
 * canary and no fortified calls. These are the mitigations whose cost is a
 * rounding error next to what they catch, and `ae checksec` reports whether an
 * artifact actually carries them.
 *
 * _FORTIFY_SOURCE needs an optimising build to do anything and warns when it
 * gets none, so it is tied to the optimised path rather than requested
 * unconditionally. A project that wants a different posture overrides it
 * through aether.toml's `[build] cflags`, which append after these.
 *
 * Windows gets the same flags as everywhere else. mingw-w64 implements
 * _FORTIFY_SOURCE in its own headers rather than by calling into libc, so the
 * check is inlined and the artifact carries no __*_chk symbol to read back;
 * the protection is there all the same, which the integration test proves by
 * running an overflow into it rather than by reading the symbol table.
 *
 * -U before -D: a toolchain that predefines _FORTIFY_SOURCE (several distro
 * GCCs do) would otherwise warn about the redefinition on every compile, and
 * a warning on every compile is a warning nobody reads. */
static const char* harden_cflags(bool optimize) {
    return optimize ? " -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2"
                    : " -fstack-protector-strong";
}

/* Link-side hardening: full RELRO where the platform has it, ASLR and a
 * non-executable stack where it needs asking for. macOS links read-only
 * dyld info and PIE by default, so it needs none of these. */
static const char* harden_ldflags(void) {
#if defined(_WIN32)
    return " -Wl,--dynamicbase -Wl,--nxcompat";
#elif defined(__APPLE__)
    return "";
#else
    return " -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack";
#endif
}

static const char* opt_flags(bool optimize) {
    /* -Wformat: with the interop lowering no longer casting literal format
     * strings to void* (#1252), the C compiler can check printf-family
     * extern calls; #line directives map its warning to the user's .ae
     * source. User cflags from aether.toml append after these flags, so
     * -Wno-format remains available to opt out. */
    if (g_coverage) return "-O0 -g --coverage -Wformat" AETHER_WRAP_CFLAGS;
    /* --profile keeps -O2 so the profile describes the code that ships,
     * and adds what a sampling profiler needs to attribute it. Checked
     * after coverage because --coverage's -O0 is a correctness
     * requirement for gcov, not a preference. */
    if (g_profile) return "-O2 -g -fno-omit-frame-pointer -Wformat" AETHER_WRAP_CFLAGS;
    /* --size optimises for bytes: -Os over -O2, and -g0 to suppress debug
     * info the compiler would otherwise emit. Checked after --profile
     * because asking for both is contradictory and the debug-oriented mode
     * is the safer reading of the intent.
     *
     * -Os, NOT -Oz, on the native path: gcc only gained -Oz in GCC 12, and
     * the CI baseline (ubuntu-22.04) ships GCC 11, where it is a hard error.
     * -Os is supported by every gcc and clang we target and gives nearly the
     * same result. The CROSS path can and does use -Oz, because zig bundles
     * its own clang and the version is not the host's to vary. */
    if (g_size) return "-Os -g0 -Wformat" AETHER_WRAP_CFLAGS;
    return optimize ? "-O2 -Wformat" AETHER_WRAP_CFLAGS
                    : "-O0 -g -Wformat" AETHER_WRAP_CFLAGS;
}

/* CRITICAL: a truncated command is never going to be right, so do not run it.
 * Emitting it anyway turned a clear condition into "clang: error: no input
 * files" with the real cause scrolled off above, which is how a long build
 * path came to look like a compiler bug (#1974). Fail with our own message
 * instead, using the same "hand back a command that fails" shape this file
 * already uses when the toolchain is missing. */
/* The command handed back when the build must fail and the reason has
 * already been printed. It has to be something that RUNS and exits
 * non-zero, because `ae` spawns it directly: there is no shell to
 * interpret a bare "exit 1", so that spelling reached the spawner as a
 * program named `exit` and produced a second, misleading error on top of
 * the real one ("could not start 'exit'"). `false` is a real program on
 * POSIX; `cmd /c exit 1` is its Windows equivalent. */
static void set_failing_cmd(char* cmd, size_t size) {
#ifdef _WIN32
    snprintf(cmd, size, "cmd /c exit 1");
#else
    snprintf(cmd, size, "false");
#endif
}

static void cmd_too_long(char* cmd, size_t size, int needed) {
    fprintf(stderr,
            "Error: the compiler command needs %d bytes and the buffer holds %zu.\n"
            "       This is almost always a very long build path: every include\n"
            "       flag carries the prefix, so the command grows with the depth\n"
            "       of the tree. Build from a shorter path, or reduce\n"
            "       extra_sources / include directories.\n",
            needed, size);
    set_failing_cmd(cmd, size);
}

/* Homebrew's include and library directories, for a native macOS build.
 *
 * Apple's clang searches /usr/local but not /opt/homebrew, which is where
 * Homebrew lives on Apple Silicon, so a module whose C needs a Homebrew
 * header (contrib.vulkan: <vulkan/vulkan.h> from vulkan-headers or MoltenVK)
 * failed with "file not found" unless every program added -I/opt/homebrew/
 * include itself. HOMEBREW_PREFIX (what `brew shellenv` exports) wins, else
 * /opt/homebrew when it exists; /usr/local needs nothing, since the toolchain
 * already searches it.
 *
 * -idirafter, not -I: the directory is searched AFTER the SDK's and aether's
 * own, so a formula's header can fill a gap but never shadow a system or
 * runtime header of the same name. The -L goes last on the link line for the
 * same reason, and only when there is a link: on `cc -c` clang reports an
 * unused -L, and that warning breaks exact-output tests. Native builds only;
 * a cross build never comes through build_gcc_cmd. */
/* FreeBSD is the same case: its cc searches neither /usr/local/include nor
 * /usr/local/lib, where every package installs, so a module whose @source C
 * needs a package's header (contrib.avcodec: <libavcodec/avcodec.h> from the
 * ffmpeg package) failed with "file not found" from a binary release, which
 * builds no archive to carry it. LOCALBASE (the ports variable) wins, else
 * /usr/local. */
/* The flags and the directories are built whole, kept for the run (#2888):
 * written into 1200 bytes from two 1100-byte paths, a long prefix cut the
 * flag mid-path and the compiler was handed a broken argument. */
static const char* macos_homebrew_flags(int linking) {
#if defined(__APPLE__) || defined(__FreeBSD__)
    static char* flags[2] = { NULL, NULL };
    if (!flags[0]) {
        /* The directory the include-list scan follows headers into too
         * (homebrew_include_dir, #3841). */
        const char* inc = homebrew_include_dir();
        if (inc) {
            char* lib = ae_path_printf("%s/lib", homebrew_prefix());
            flags[0] = ae_path_printf(" -idirafter \"%s\"", inc);
            flags[1] = lib && dir_exists(lib)
                ? ae_path_printf(" -idirafter \"%s\" -L\"%s\"", inc, lib)
                : ae_path_printf("%s", flags[0]);
            free(lib);
        } else {
            flags[0] = ae_path_printf("%s", "");
            flags[1] = ae_path_printf("%s", "");
        }
    }
    return flags[linking ? 1 : 0];
#else
    (void)linking;
    return "";
#endif
}

/* Is `tok` one of the space-separated tokens of `list`? */
static bool link_list_has(const char* list, const char* tok) {
    size_t n = strlen(tok);
    for (const char* p = list; p && *p; ) {
        while (*p == ' ') p++;
        const char* e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == n && strncmp(p, tok, n) == 0) return true;
        p = e;
    }
    return false;
}

/* contrib.sqlite on a toolchain with no libaether_sqlite.a.
 *
 * The module's @link asks for `-laether_sqlite -lsqlite3`, the veneer and
 * SQLite archives `make contrib` builds beside libaether.a. A binary release
 * builds no contrib archives -- it ships contrib/sqlite's veneer and the
 * pinned amalgamation as source (#1372, #2208) -- so a release-only install
 * failed every `import contrib.sqlite` with "library 'aether_sqlite' not
 * found", while the contribs that ship C with @source (contrib.jq,
 * contrib.quickjs, ...) compile it into the program. Do the same here: when
 * no archive is there, compile the veneer and the amalgamation (both cached,
 * the amalgamation being a ~260k-line TU) as the cross build already does,
 * and link the objects in place of the two -l flags. A toolchain that has the
 * archive keeps it, and so does one with no amalgamation to compile (the
 * system-library route `make contrib` falls back to).
 *
 * Returns `ae_link` itself when nothing changes, else a string that lives
 * until the next call; NULL when a compile failed (said). */
static const char* vendored_sqlite_link(const char* cc, const char* ae_link,
                                        const char* user_cflags) {
    static char* rewritten = NULL;
    if (g_emit_obj || g_emit_csrc) return ae_link;          /* no link */
    if (!link_list_has(ae_link, "-laether_sqlite")) return ae_link;
    if (tc.has_lib) {
        char lib_dir[1024];
        snprintf(lib_dir, sizeof(lib_dir), "%s", tc.lib);
        char* bs = strrchr(lib_dir, '\\');
        char* fs = strrchr(lib_dir, '/');
        char* slash = (!bs) ? fs : (!fs) ? bs : (bs > fs ? bs : fs);
        if (slash) *slash = '\0';
        char a[1200];
        snprintf(a, sizeof(a), "%s/contrib/libaether_sqlite.a", lib_dir);
        if (path_exists(a)) return ae_link;
        snprintf(a, sizeof(a), "%s/libaether_sqlite.a", lib_dir);
        if (path_exists(a)) return ae_link;
    }
    char amal[1200];
    snprintf(amal, sizeof(amal), "%s/contrib/sqlite/amalgamation/sqlite3.c", tc.src_root);
    if (!path_exists(amal)) return ae_link;

#ifdef _WIN32
    const char* pic = "";
#else
    const char* pic = " -fPIC";
#endif
    /* The relation limit too (#3848): SQLite's C compares doubles. */
    char* flags = ae_strdup_printf("-O2%s%s%s%s", pic, gcc_relation_flags(cc),
                                   user_cflags[0] ? " " : "", user_cflags);
    if (!flags) {
        fprintf(stderr, "Error: out of memory building the contrib.sqlite compile command.\n");
        return NULL;
    }
    char objs[3400] = "";
    bool ok = ae_vendored_sqlite(tc.src_root, "host", cc, flags, NULL, objs, sizeof(objs));
    free(flags);
    if (!ok) return NULL;

    /* The objects take -laether_sqlite's place; -lsqlite3 goes, the
     * amalgamation object being SQLite itself. */
    size_t cap = strlen(ae_link) + strlen(objs) + 2;
    char* out = malloc(cap);
    if (!out) {
        fprintf(stderr, "Error: out of memory building the link command.\n");
        return NULL;
    }
    size_t o = 0;
    for (const char* p = ae_link; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* e = p;
        while (*e && *e != ' ') e++;
        size_t n = (size_t)(e - p);
        const char* put = p;
        size_t put_n = n;
        if (n == 15 && strncmp(p, "-laether_sqlite", 15) == 0) {
            put = objs[0] == ' ' ? objs + 1 : objs;
            put_n = strlen(put);
        } else if (n == 9 && strncmp(p, "-lsqlite3", 9) == 0) {
            put_n = 0;
        }
        if (put_n) {
            if (o) out[o++] = ' ';
            memcpy(out + o, put, put_n);
            o += put_n;
        }
        p = e;
    }
    out[o] = '\0';
    free(rewritten);
    rewritten = out;
    return rewritten;
}

/* contrib.xmp on a toolchain with no libaether_xmp.a: the same as
 * contrib.sqlite above. The module's @link asks for `-laether_xmp -lxmp`;
 * a binary release ships contrib/xmp's veneer and the pinned libxmp source
 * instead of the archives, so compile them (each object and the archive
 * cached, ae_vendored_xmp) and link them in place of the two -l flags. A
 * toolchain that has the archive keeps it, and so does one with no libxmp
 * source to compile (the system-library route `make contrib` falls back to).
 *
 * Returns `ae_link` itself when nothing changes, else a string that lives
 * until the next call; NULL when a compile failed (said). */
static const char* vendored_xmp_link(const char* cc, const char* ae_link,
                                     const char* user_cflags) {
    static char* rewritten = NULL;
    if (g_emit_obj || g_emit_csrc) return ae_link;          /* no link */
    if (!link_list_has(ae_link, "-laether_xmp")) return ae_link;
    if (tc.has_lib) {
        char lib_dir[1024];
        snprintf(lib_dir, sizeof(lib_dir), "%s", tc.lib);
        char* bs = strrchr(lib_dir, '\\');
        char* fs = strrchr(lib_dir, '/');
        char* slash = (!bs) ? fs : (!fs) ? bs : (bs > fs ? bs : fs);
        if (slash) *slash = '\0';
        char a[1200];
        snprintf(a, sizeof(a), "%s/contrib/libaether_xmp.a", lib_dir);
        if (path_exists(a)) return ae_link;
        snprintf(a, sizeof(a), "%s/libaether_xmp.a", lib_dir);
        if (path_exists(a)) return ae_link;
    }
    char list[1200];
    snprintf(list, sizeof(list), "%s/contrib/xmp/libxmp/sources.txt", tc.src_root);
    if (!path_exists(list)) return ae_link;

#ifdef _WIN32
    const char* pic = "";
#else
    const char* pic = " -fPIC";
#endif
    char* flags = ae_strdup_printf("-O2%s%s%s%s", pic, gcc_relation_flags(cc),
                                   user_cflags[0] ? " " : "", user_cflags);
    if (!flags) {
        fprintf(stderr, "Error: out of memory building the contrib.xmp compile command.\n");
        return NULL;
    }
    /* The archiver that goes with the compiler: zig's own beside `zig cc`. */
    const char* ar = strncmp(cc, "zig cc", 6) == 0 ? "zig ar" : "ar";
    char objs[3400] = "";
    bool ok = ae_vendored_xmp(tc.src_root, "host", cc, ar, flags, NULL,
                              objs, sizeof(objs), NULL, NULL);
    free(flags);
    if (!ok) return NULL;

    /* The veneer and the archive take -laether_xmp's place; -lxmp goes. */
    size_t cap = strlen(ae_link) + strlen(objs) + 2;
    char* out = malloc(cap);
    if (!out) {
        fprintf(stderr, "Error: out of memory building the link command.\n");
        return NULL;
    }
    size_t o = 0;
    for (const char* p = ae_link; *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* e = p;
        while (*e && *e != ' ') e++;
        size_t n = (size_t)(e - p);
        const char* put = p;
        size_t put_n = n;
        if (n == 12 && strncmp(p, "-laether_xmp", 12) == 0) {
            put = objs[0] == ' ' ? objs + 1 : objs;
            put_n = strlen(put);
        } else if (n == 5 && strncmp(p, "-lxmp", 5) == 0) {
            put_n = 0;
        }
        if (put_n) {
            if (o) out[o++] = ' ';
            memcpy(out + o, put, put_n);
            o += put_n;
        }
        p = e;
    }
    out[o] = '\0';
    free(rewritten);
    rewritten = out;
    return rewritten;
}

/* #2757: a source build (`ae build --trace`, or a toolchain with no
 * libaether.a) handed every runtime source to the one compiler command that
 * links the program, and the compiler took them one after another: about 90
 * sources, 150 s of `ae build --trace` on a Windows CI runner. They are
 * compiled to objects here first, as many at a time as there are
 * processors, and the link takes the objects.
 *
 * Anything this cannot do the old way still does: a failed compile, a
 * compiler that is a Windows batch file (whose command line cmd.exe caps),
 * one processor or one source leave the sources on the link command, which
 * then compiles them as before and reports an error as before. */

static int ae_cpu_count(void) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    long n = (long)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    return (int)n;
}

/* How many C compilers to run at once (#4302): --jobs, or one a processor. */
static int compile_jobs(void) {
    return g_jobs > 0 ? g_jobs : ae_cpu_count();
}

/* --units=auto: a unit a processor, up to 8; each one reads the whole file,
 * so more gain little and take memory each. */
static int auto_units(void) {
    int n = ae_cpu_count();
    return n < 1 ? 1 : n > 8 ? 8 : n;
}

/* Runs the commands `cmds[0..n)` at most `jobs` at a time, each one's
 * stdout and stderr in the file `logs[i]`. Starts nothing more after a
 * failure, waits for what is running, and returns the index of the first
 * command that failed or could not start, or -1 when all succeeded. */
static int ae_run_parallel(char* const* cmds, char* const* logs, int n, int jobs) {
    int failed = -1, next = 0, running = 0;
#ifdef _WIN32
    HANDLE hs[MAXIMUM_WAIT_OBJECTS];
    int hidx[MAXIMUM_WAIT_OBJECTS];
    if (jobs > MAXIMUM_WAIT_OBJECTS) jobs = MAXIMUM_WAIT_OBJECTS;
    while (next < n || running > 0) {
        while (failed < 0 && next < n && running < jobs) {
            char** argv = ae_split_command(cmds[next], NULL);
            int argc = 0;
            size_t room = 0;
            for (; argv && argv[argc]; argc++) room += 2 * strlen(argv[argc]) + 3;
            char** list = argc ? malloc(((size_t)argc + 1) * sizeof(char*) + room) : NULL;
            if (!list) { free(argv); failed = next; break; }
            char* w = (char*)list + ((size_t)argc + 1) * sizeof(char*);
            for (int i = 0; i < argc; i++) {
                list[i] = w;
                w = win_quote_arg(argv[i], w);
                *w++ = '\0';
            }
            list[argc] = NULL;
            /* The child takes the C runtime's descriptors 1 and 2 as they
             * are when it starts: pointed at its log for that moment. */
            int fd = _open(logs[next], _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
            if (fd < 0) { free(list); free(argv); failed = next; break; }
            fflush(stdout);
            fflush(stderr);
            int saved1 = _dup(1), saved2 = _dup(2);
            _dup2(fd, 1);
            _dup2(fd, 2);
            _close(fd);
            intptr_t h = _spawnvp(_P_NOWAIT, argv[0], (const char* const*)list);
            if (saved1 >= 0) { _dup2(saved1, 1); _close(saved1); }
            if (saved2 >= 0) { _dup2(saved2, 2); _close(saved2); }
            free(list);
            free(argv);
            if (h == -1) { failed = next; break; }
            hs[running] = (HANDLE)h;
            hidx[running] = next;
            running++;
            next++;
        }
        if (running == 0) break;
        DWORD r = WaitForMultipleObjects((DWORD)running, hs, FALSE, INFINITE);
        if (r < WAIT_OBJECT_0 || r >= WAIT_OBJECT_0 + (DWORD)running) {
            /* Nothing to wait on any more: end the rest rather than leave
             * them compiling into a directory about to be removed. */
            for (int k = 0; k < running; k++) {
                TerminateProcess(hs[k], 1);
                CloseHandle(hs[k]);
            }
            return failed >= 0 ? failed : hidx[0];
        }
        int k = (int)(r - WAIT_OBJECT_0);
        DWORD code = 1;
        GetExitCodeProcess(hs[k], &code);
        CloseHandle(hs[k]);
        if (code != 0 && failed < 0) failed = hidx[k];
        hs[k] = hs[running - 1];
        hidx[k] = hidx[running - 1];
        running--;
    }
#else
    pid_t* pids = calloc((size_t)n, sizeof(pid_t));
    if (!pids) return 0;
    while (next < n || running > 0) {
        while (failed < 0 && next < n && running < jobs) {
            char** argv = ae_split_command(cmds[next], NULL);
            if (!argv || !argv[0]) { free(argv); failed = next; break; }
            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, logs[next],
                                             O_WRONLY | O_CREAT | O_TRUNC, 0600);
            posix_spawn_file_actions_adddup2(&fa, STDOUT_FILENO, STDERR_FILENO);
            pid_t pid;
            int ret = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
            posix_spawn_file_actions_destroy(&fa);
            free(argv);
            if (ret != 0) { failed = next; break; }
            pids[next] = pid;
            running++;
            next++;
        }
        if (running == 0) break;
        int status = 0;
        pid_t p = waitpid(-1, &status, 0);
        if (p < 0) {
            if (errno == EINTR) continue;
            break;   /* ECHILD: none of ours is left */
        }
        int ours = 0;
        for (int i = 0; i < next; i++) {
            if (pids[i] != p) continue;
            ours = 1;
            pids[i] = 0;
            running--;
            int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (!ok && failed < 0) failed = i;
            break;
        }
        /* Another child of ae's, such as the `--version` run started beside
         * the key's walks (#3842): its status goes to its own wait. */
        if (!ours) child_reaped_early(p, status);
    }
    free(pids);
#endif
    return failed;
}

/* One private directory per ae process, for every file ae writes to a temp
 * place and then reads back, compiles or runs (#3745, #3744): generated C,
 * binaries, compiler probes, captured output, downloaded JSON. A name in the
 * shared temp directory such as $TMPDIR/_ae_<pid>.c can be made first by
 * another local user, as a file or a symlink, and changed between the write
 * and the compile; the pid in it guards against none of that. mkdtemp makes
 * the directory under a name no one can guess, mode 0700, so no one else
 * can make, replace or change anything inside it. It is made on first use
 * and removed when the process that made it exits. %TEMP% on Windows is
 * already the user's own, but the directory is made there too, so every
 * platform keeps its temp files in one place. NULL, with a message, when it
 * cannot be made. */
static char g_private_tmp[1024];
static int g_private_tmp_pid;

static void ae_remove_private_tmp(void) {
    /* Only in the process that made it: a forked child that leaves through
     * exit() runs the atexit handlers it inherited. */
    if (g_private_tmp[0] && g_private_tmp_pid == (int)getpid()) ae_remove_tree(g_private_tmp);
    g_private_tmp[0] = '\0';
}

const char* ae_private_temp_dir(void) {
    if (g_private_tmp[0] && g_private_tmp_pid == (int)getpid()) return g_private_tmp;
    g_private_tmp[0] = '\0';
#ifdef _WIN32
    /* No mkdtemp: a fresh name, made with _mkdir, which fails when anything
     * is there already, so a name is only ever used once it is ours. */
    static unsigned seq = 0;
    for (int tries = 0; tries < 100; tries++) {
        snprintf(g_private_tmp, sizeof(g_private_tmp), "%s/ae-%d-%lu-%u", get_temp_dir(),
                 (int)getpid(), (unsigned long)GetTickCount(), seq++);
        for (char* q = g_private_tmp; *q; q++) if (*q == '\\') *q = '/';
        if (_mkdir(g_private_tmp) == 0) break;
        g_private_tmp[0] = '\0';
    }
#else
    snprintf(g_private_tmp, sizeof(g_private_tmp), "%s/ae-XXXXXX", get_temp_dir());
    if (!mkdtemp(g_private_tmp)) g_private_tmp[0] = '\0';
#endif
    if (!g_private_tmp[0]) {
        fprintf(stderr, "ae: cannot make a private directory under %s: %s\n",
                get_temp_dir(), strerror(errno));
        return NULL;
    }
    static int registered = 0;
    if (!registered) {
        registered = 1;
        atexit(ae_remove_private_tmp);
    }
    g_private_tmp_pid = (int)getpid();
    return g_private_tmp;
}

/* `name` inside ae_private_temp_dir, into out. 0 when the directory cannot
 * be made or the path does not fit (out is then ""). */
int ae_private_temp_path(char* out, size_t out_size, const char* name) {
    const char* dir = ae_private_temp_dir();
    if (out_size) out[0] = '\0';
    if (!dir) return 0;
    int n = snprintf(out, out_size, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= out_size) {
        if (out_size) out[0] = '\0';
        return 0;
    }
    return 1;
}

/* The object directory of this process's source build, removed at exit. */
static char g_rt_obj_dir[1024];

static void ae_remove_rt_obj_dir(void) {
    if (g_rt_obj_dir[0]) ae_remove_tree(g_rt_obj_dir);
    g_rt_obj_dir[0] = '\0';
}

static int ae_make_rt_obj_dir(void) {
    if (g_rt_obj_dir[0]) return 1;
#ifdef _WIN32
    static int seq = 0;
    for (int tries = 0; tries < 100; tries++) {
        snprintf(g_rt_obj_dir, sizeof(g_rt_obj_dir), "%s/ae-rtobj-%d-%d",
                 get_temp_dir(), (int)getpid(), seq++);
        for (char* q = g_rt_obj_dir; *q; q++) if (*q == '\\') *q = '/';
        if (_mkdir(g_rt_obj_dir) == 0) break;
        g_rt_obj_dir[0] = '\0';
    }
#else
    snprintf(g_rt_obj_dir, sizeof(g_rt_obj_dir), "%s/ae-rtobj-XXXXXX", get_temp_dir());
    if (!mkdtemp(g_rt_obj_dir)) g_rt_obj_dir[0] = '\0';
#endif
    if (!g_rt_obj_dir[0]) return 0;
    atexit(ae_remove_rt_obj_dir);
    return 1;
}

/* Compiles the runtime sources of `srcs` (the quoted list a source build
 * links) with `cc` and the compile flags `cflags`, in parallel, and returns
 * the quoted list of their objects for the link (heap, the caller frees),
 * or NULL to leave the sources on the link command as before. */
static char* ae_precompile_runtime_srcs(const char* cc, const char* cflags, const char* srcs) {
    if (!srcs || !srcs[0]) return NULL;
    int jobs = compile_jobs();
    if (jobs < 2) return NULL;
#ifdef _WIN32
    char** ccv = ae_split_command(cc, NULL);
    int batch = !ccv || !ccv[0] || win_prog_is_batch(ccv[0]);
    free(ccv);
    if (batch) return NULL;
#endif
    int n = 0;
    char** src = ae_split_command(srcs, &n);
    if (!src || n < 2 || !ae_make_rt_obj_dir()) { free(src); return NULL; }
    char** cmds = calloc((size_t)n, sizeof(char*));
    char** logs = calloc((size_t)n, sizeof(char*));
    char** objs = calloc((size_t)n, sizeof(char*));
    char* list = NULL;
    size_t list_len = 0;
    int ok = cmds && logs && objs;
    for (int i = 0; ok && i < n; i++) {
        const char* base = strrchr(src[i], '/');
        const char* b2 = strrchr(src[i], '\\');
        if (b2 && (!base || b2 > base)) base = b2;
        base = base ? base + 1 : src[i];
        /* The index keeps two sources of one name apart. */
        objs[i] = ae_path_printf("%s/%d_%s.o", g_rt_obj_dir, i, base);
        logs[i] = ae_path_printf("%s/%d_%s.log", g_rt_obj_dir, i, base);
        cmds[i] = ae_strdup_printf("%s %s -c \"%s\" -o \"%s\"", cc, cflags, src[i], objs[i]);
        if (!objs[i] || !logs[i] || !cmds[i]) { ok = 0; break; }
        list_len += strlen(objs[i]) + 4;
    }
    if (ok) {
        if (tc.verbose)
            fprintf(stderr, "[cmd] compiling %d runtime sources, %d at a time, into %s\n",
                    n, jobs, g_rt_obj_dir);
        int failed = ae_run_parallel(cmds, logs, n, jobs);
        if (failed >= 0) {
            if (tc.verbose)
                fprintf(stderr, "[cmd] %s failed; the link command compiles the sources\n",
                        cmds[failed]);
            ok = 0;
        }
    }
    if (ok && (list = malloc(list_len + 1)) != NULL) {
        size_t o = 0;
        for (int i = 0; i < n; i++)
            o += (size_t)snprintf(list + o, list_len + 1 - o, "\"%s\" ", objs[i]);
    }
    for (int i = 0; i < n; i++) {
        if (cmds) free(cmds[i]);
        if (logs) free(logs[i]);
        if (objs) free(objs[i]);
    }
    free(cmds);
    free(logs);
    free(objs);
    free(src);
    return ok ? list : NULL;
}

/* The output a compile that failed left in its log, on stderr. */
static void print_compile_log(const char* log) {
    FILE* lf = fopen(log, "r");
    if (!lf) return;
    char buf[4096];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), lf)) > 0) fwrite(buf, 1, got, stderr);
    fclose(lf);
}

/* #4174: the units the generated C at `c_file` is divided into, as one of the
 * comment lines it begins with says; 1 when it is not divided. */
static int generated_c_units(const char* c_file) {
    FILE* f = fopen(c_file, "r");
    if (!f) return 1;
    char* line = NULL;
    size_t cap = 0;
    int units = 1;
    while (ae_read_line(f, &line, &cap) > 0 && strncmp(line, "//", 2) == 0) {
        if (strncmp(line, C_UNITS_MARK, strlen(C_UNITS_MARK)) == 0)
            units = atoi(line + strlen(C_UNITS_MARK));
    }
    free(line);
    fclose(f);
    return units > 1 && units <= C_UNITS_MAX ? units : 1;
}

/* The generated C as the link command names it: the file, quoted, or the
 * objects of its units, compiled here in parallel with `cc` and the compile
 * flags `flags` (#4174). Heap, the caller frees. NULL after printing why. */
static char* generated_c_link_arg(const char* cc, const char* flags, const char* c_file) {
    int n = generated_c_units(c_file);
    if (n < 2) return ae_strdup_printf("\"%s\"", c_file);
    if (!ae_make_rt_obj_dir()) {
        fprintf(stderr, "Error: could not make a directory for the units' objects.\n");
        return NULL;
    }
    char** cmds = calloc((size_t)n, sizeof(char*));
    char** logs = calloc((size_t)n, sizeof(char*));
    char* list = strdup("");
    int ok = cmds && logs && list;
    for (int i = 0; ok && i < n; i++) {
        logs[i] = ae_path_printf("%s/unit%d.log", g_rt_obj_dir, i);
        cmds[i] = ae_strdup_printf("%s %s -DAETHER_UNIT=%d -c \"%s\" -o \"%s/unit%d.o\"",
                                   cc, flags, i, c_file, g_rt_obj_dir, i);
        char* more = ae_strdup_printf("%s%s\"%s/unit%d.o\"", list, i ? " " : "", g_rt_obj_dir, i);
        free(list);
        list = more;
        ok = logs[i] && cmds[i] && list;
        if (ok && tc.verbose) fprintf(stderr, "[cmd] %s\n", cmds[i]);
    }
    if (!ok) fprintf(stderr, "Error: out of memory compiling the program's units.\n");
    if (ok) {
        int failed = ae_run_parallel(cmds, logs, n, compile_jobs());
        if (failed >= 0) {
            fprintf(stderr, "Error: compiling unit %d of %d of the generated C failed:\n", failed, n);
            print_compile_log(logs[failed]);
            ok = 0;
        }
        /* The compiler's warnings, as a compile of one unit shows them. */
        for (int i = 0; ok && i < n; i++) print_compile_log(logs[i]);
    }
    for (int i = 0; i < n; i++) {
        if (cmds) free(cmds[i]);
        if (logs) free(logs[i]);
    }
    free(cmds);
    free(logs);
    if (ok) return list;
    free(list);
    return NULL;
}

/* Compiles each module @source file of `srcs` (the quoted list
 * get_aether_source_files reads) with `cc`, the program's compile flags
 * `base`, and its own module's flags only (source_file_module_flags), in
 * parallel, and returns the quoted list of the objects for the link (heap,
 * the caller frees). One module's @cflags then reach that module's C and no
 * other's: aether-ui's -fobjc-arc no longer compiles another module's
 * manual retain/release .m with ARC. NULL on failure, after printing the
 * compiler's output, or when out of memory. */
char* compile_module_sources_apart(const char* cc, const char* base,
                                   const char* c_file, const char* srcs) {
    int n = 0;
    char** src = ae_split_command(srcs, &n);
    if (!src) { fprintf(stderr, "Error: out of memory listing the @source files.\n"); return NULL; }
    if (n == 0) { free(src); return strdup(""); }
    if (!ae_make_rt_obj_dir()) {
        fprintf(stderr, "Error: could not make a directory for the modules' objects.\n");
        free(src);
        return NULL;
    }
    char** cmds = calloc((size_t)n, sizeof(char*));
    char** logs = calloc((size_t)n, sizeof(char*));
    char** objs = calloc((size_t)n, sizeof(char*));
    char* list = NULL;
    size_t list_len = 0;
    int ok = cmds && logs && objs;
    for (int i = 0; ok && i < n; i++) {
        const char* b = strrchr(src[i], '/');
        const char* b2 = strrchr(src[i], '\\');
        if (b2 && (!b || b2 > b)) b = b2;
        b = b ? b + 1 : src[i];
        char* own = source_file_module_flags(c_file, src[i]);
        objs[i] = ae_path_printf("%s/src%d_%s.o", g_rt_obj_dir, i, b);
        logs[i] = ae_path_printf("%s/src%d_%s.log", g_rt_obj_dir, i, b);
        cmds[i] = own ? ae_strdup_printf("%s %s %s -c \"%s\" -o \"%s\"", cc, base, own, src[i], objs[i])
                      : NULL;
        free(own);
        if (!objs[i] || !logs[i] || !cmds[i]) { ok = 0; break; }
        if (tc.verbose) fprintf(stderr, "[cmd] %s\n", cmds[i]);
        list_len += strlen(objs[i]) + 4;
    }
    if (!ok) fprintf(stderr, "Error: out of memory compiling the modules' @source files.\n");
    if (ok) {
        int failed = ae_run_parallel(cmds, logs, n, compile_jobs());
        if (failed >= 0) {
            fprintf(stderr, "Error: compiling %s failed:\n", src[failed]);
            print_compile_log(logs[failed]);
            ok = 0;
        }
    }
    if (ok && (list = malloc(list_len + 1)) != NULL) {
        size_t o = 0;
        list[0] = '\0';
        for (int i = 0; i < n; i++)
            o += (size_t)snprintf(list + o, list_len + 1 - o, " \"%s\"", objs[i]);
    }
    for (int i = 0; i < n; i++) {
        if (cmds) free(cmds[i]);
        if (logs) free(logs[i]);
        if (objs) free(objs[i]);
    }
    free(cmds);
    free(logs);
    free(objs);
    free(src);
    return ok ? list : NULL;
}

/* The --extra files that are not also a module's @source file (those
 * compile apart, with their module's flags). Heap; NULL when out of memory. */
char* extras_without_module_sources(const char* extra, const char* srcs) {
    size_t cap = (extra ? strlen(extra) : 0) + 2;
    char* out = malloc(cap);
    if (!out) return NULL;
    out[0] = '\0';
    char e[4096], m[4096];
    const char* ec = extra ? extra : "";
    while (extras_next(&ec, e, sizeof(e))) {
        int is_module = 0;
        const char* mc = srcs ? srcs : "";
        while (!is_module && extras_next(&mc, m, sizeof(m)))
            if (same_source_file(e, m)) is_module = 1;
        if (!is_module) extras_append(out, cap, e);
    }
    return out;
}

/* The source list for the link when module sources compile apart: the
 * --extra files that are not module sources, then the module sources'
 * objects. `pic` is "-fPIC " for a shared library, "-fPIE " for a
 * position-independent executable. Heap; NULL after saying why. */
static char* scoped_source_list(const char* cc, const char* compile_flags, const char* pic,
                                const char* c_file, const char* extra_files,
                                const char* module_srcs, const char* include_dirs) {
    char* base = ae_strdup_printf("%s%s %s %s%s", pic, compile_flags, tc_include_flags(),
                                  include_dirs ? include_dirs : "",
#if defined(__APPLE__) || defined(__FreeBSD__)
                                  macos_homebrew_flags(0)
#else
                                  ""
#endif
                                  );
    char* objs = base ? compile_module_sources_apart(cc, base, c_file, module_srcs) : NULL;
    free(base);
    if (!objs) return NULL;
    char* own = extras_without_module_sources(extra_files, module_srcs);
    char* list = own ? ae_strdup_printf("%s%s", own, objs) : NULL;
    if (!list) fprintf(stderr, "Error: out of memory listing the sources.\n");
    free(own);
    free(objs);
    return list;
}

/* Whether the words of `cc` and `flags` ask for link-time optimisation: the
 * last of -flto, -flto=<how> and -fno-lto decides, as it does for GCC and
 * Clang. */
static int ae_flags_enable_lto(const char* cc, const char* flags) {
    int lto = 0;
    const char* parts[2] = { cc, flags };
    for (int k = 0; k < 2; k++) {
        const char* p = parts[k];
        while (p && *p) {
            while (*p == ' ' || *p == '\t') p++;
            const char* w = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            size_t n = (size_t)(p - w);
            if ((n == 5 && strncmp(w, "-flto", 5) == 0) || (n > 6 && strncmp(w, "-flto=", 6) == 0))
                lto = 1;
            else if (n == 8 && strncmp(w, "-fno-lto", 8) == 0)
                lto = 0;
        }
    }
    return lto;
}

/* What compiler `cc` answers to -print-prog-name=`prog`: a path that exists,
 * quoted, as a command (malloc'd); "ar" for a bare `ar`, which PATH holds;
 * else NULL. GCC answers with the bare name when it has no such program of
 * its own, and that says nothing about which one PATH holds. */
static char* cc_prog_name(const char* cc, const char* prog) {
    char out_path[1100];
    if (!ae_private_temp_path(out_path, sizeof(out_path), "ae_ar_name.out")) return NULL;
    char* cmd = ae_strdup_printf("%s -print-prog-name=%s", cc, prog);
    char line[1100] = "";
    if (cmd && run_cmd_capture_stdout(cmd, out_path) == 0) {
        FILE* f = fopen(out_path, "r");
        if (f) {
            if (!fgets(line, sizeof(line), f)) line[0] = '\0';
            fclose(f);
        }
    }
    free(cmd);
    remove(out_path);
    line[strcspn(line, "\r\n")] = '\0';
    if (strchr(line, '/') || strchr(line, '\\'))
        return path_exists(line) ? ae_strdup_printf("\"%s\"", line) : NULL;
    return strcmp(line, "ar") == 0 && strcmp(prog, "ar") == 0 ? ae_strdup_printf("ar") : NULL;
}

/* `base` with the last `from` in it replaced by `to` (gcc.exe to gcc-ar.exe,
 * x86_64-linux-gnu-gcc-13 to x86_64-linux-gnu-gcc-ar-13, clang-17 to
 * llvm-ar-17), else `fallback`, into out. */
static void ae_sibling_name(const char* base, const char* from, const char* to,
                            const char* fallback, char* out, size_t outsz) {
    const char* at = NULL;
    for (const char* s = strstr(base, from); s; s = strstr(s + 1, from)) at = s;
    if (at)
        snprintf(out, outsz, "%.*s%s%s", (int)(at - base), base, to, at + strlen(from));
    else
        snprintf(out, outsz, "%s", fallback);
}

/* The archivers to try, in order, for the runtime compiler `cc` builds with
 * `cflags`, as commands (malloc'd) into `out`; how many. `zig cc` is zig's
 * clang, and its archiver is `zig ar`, which reads zig's LLVM bitcode as
 * well: asked for one, zig's clang names whatever `ar` PATH holds (on one
 * Windows box, another toolchain's). Any other compiler names its own `ar`
 * with -print-prog-name=ar, as GCC gives the ar of its binutils.
 *
 * Under -flto the objects are the compiler's own intermediate code, and an
 * archiver indexes their symbols only through the compiler's plugin: GCC's
 * slim LTO objects went into the archive unindexed (`ar`: "plugin needed to
 * handle lto object"), its index naming only __gnu_lto_slim, so the link found
 * none of the runtime's symbols, and every later build linked that archive
 * from the cache and failed too. So the compiler's LTO-aware archiver comes
 * first: gcc-ar, which loads GCC's plugin, or llvm-ar, which reads bitcode,
 * by the compiler's name; each beside the compiler, then where the compiler
 * says, then on PATH; and plain `ar` last, which indexes fat LTO objects.
 * ae_cached_runtime keeps the first archive that has a symbol index. */
static int runtime_archivers(const char* cc, const char* cflags, char** out, int max) {
    int n = 0;
    /* The first word, without quotes, and where the second one starts. */
    const char* p = cc;
    while (*p == ' ') p++;
    char first[1100];
    size_t fn = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && fn + 1 < sizeof(first)) first[fn++] = *p++;
        if (*p == '"') p++;
    } else {
        while (*p && *p != ' ' && fn + 1 < sizeof(first)) first[fn++] = *p++;
    }
    first[fn] = '\0';
    while (*p == ' ') p++;
    const char* base = first;
    for (const char* q = first; *q; q++)
        if (*q == '/' || *q == '\\') base = q + 1;
    if ((strcmp(base, "zig") == 0 || strcmp(base, "zig.exe") == 0 ||
         strcmp(base, "ZIG.EXE") == 0) &&
        strncmp(p, "cc", 2) == 0 && (p[2] == ' ' || p[2] == '\0')) {
        out[n] = ae_strdup_printf("\"%s\" ar", first);
        return out[n] ? 1 : 0;
    }

    if (ae_flags_enable_lto(cc, cflags)) {
        char* resolved = ae_resolve_program(first);
        const char* rbase = resolved ? resolved : first;
        for (const char* q = rbase; *q; q++)
            if (*q == '/' || *q == '\\') rbase = q + 1;
        char gcc_ar[300], llvm_ar[300];
        ae_sibling_name(rbase, "gcc", "gcc-ar", "gcc-ar", gcc_ar, sizeof(gcc_ar));
        ae_sibling_name(rbase, "clang", "llvm-ar", "llvm-ar", llvm_ar, sizeof(llvm_ar));
        const char* tools[2];
        int clang_named = strstr(rbase, "clang") != NULL;
        tools[0] = clang_named ? llvm_ar : gcc_ar;
        tools[1] = clang_named ? gcc_ar : llvm_ar;
        for (int t = 0; t < 2 && n < max - 1; t++) {
            char* found = NULL;
            /* Beside the compiler, under the compiler's own name for it. */
            if (resolved) {
                char* beside = ae_path_printf("%.*s%s", (int)(rbase - resolved), resolved,
                                              tools[t]);
                char* there = beside ? ae_resolve_program(beside) : NULL;
                if (there) found = ae_strdup_printf("\"%s\"", there);
                free(there);
                free(beside);
            }
            /* Where the compiler says it is; then PATH, by the plain name. */
            const char* plain = t == (clang_named ? 0 : 1) ? "llvm-ar" : "gcc-ar";
            if (!found) found = cc_prog_name(cc, plain);
            if (!found) {
                char* on_path = ae_resolve_program(plain);
                if (on_path) found = ae_strdup_printf("\"%s\"", on_path);
                free(on_path);
            }
            if (found) out[n++] = found;
        }
        free(resolved);
    }
    if (n < max) {
        char* ar = cc_prog_name(cc, "ar");
        if (ar) out[n++] = ar;
    }
    return n;
}

/* Whether the archive at `path` has a symbol index that names its members'
 * symbols, the index a linker selects members by. The first member is the
 * index: `/` (32-bit offsets) or `/SYM64/` in the GNU and COFF layout, a
 * count and then the names; `__.SYMDEF` (`_64`, ` SORTED`) in the BSD and
 * Darwin one, its name inline or after `#1/<length>`. An index naming
 * __gnu_lto_slim is one an archiver made without GCC's LTO plugin: it has
 * that marker of a slim LTO object and none of the object's own symbols. */
static int ae_archive_has_symbol_index(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hdr[60];
    char magic[8];
    int ok = 0;
    if (fread(magic, 1, 8, f) == 8 && memcmp(magic, "!<arch>\n", 8) == 0 &&
        fread(hdr, 1, 60, f) == 60) {
        char field[11];
        memcpy(field, hdr + 48, 10);
        field[10] = '\0';
        unsigned long long size = strtoull(field, NULL, 10);
        unsigned char* d = size > 0 && size < (256ULL << 20) ? malloc((size_t)size) : NULL;
        if (d && fread(d, 1, (size_t)size, f) == (size_t)size) {
            int gnu_width = memcmp(hdr, "/               ", 16) == 0 ? 4
                          : memcmp(hdr, "/SYM64/         ", 16) == 0 ? 8 : 0;
            if (gnu_width) {
                /* A big-endian count, the offsets, then the names. */
                unsigned long long count = 0;
                if (size >= (unsigned long long)gnu_width)
                    for (int i = 0; i < gnu_width; i++) count = (count << 8) | d[i];
                unsigned long long at = (unsigned long long)gnu_width + count * gnu_width;
                ok = count > 0 && count <= size && at <= size;
                for (unsigned long long k = 0; ok && k < count; k++) {
                    const unsigned char* name = d + at;
                    const unsigned char* end = memchr(name, '\0', (size_t)(size - at));
                    if (!end) { ok = 0; break; }
                    if (strcmp((const char*)name, "__gnu_lto_slim") == 0) ok = 0;
                    at += (unsigned long long)(end - name) + 1;
                }
            } else {
                /* BSD: the name inline, or #1/<length> and then the name. */
                const unsigned char* body = d;
                unsigned long long left = size;
                char name[40] = "";
                if (memcmp(hdr, "#1/", 3) == 0) {
                    /* The length is the rest of the 16-byte name field,
                     * read from a terminated copy of it: the header is not
                     * a string, and its last field may be digits too. */
                    char lenf[14];
                    memcpy(lenf, hdr + 3, 13);
                    lenf[13] = '\0';
                    unsigned long long nlen = strtoull(lenf, NULL, 10);
                    if (nlen < sizeof(name) && nlen <= size) {
                        memcpy(name, d, (size_t)nlen);
                        name[nlen] = '\0';
                        body = d + nlen;
                        left = size - nlen;
                    }
                } else {
                    memcpy(name, hdr, 16);
                    name[16] = '\0';
                }
                if (strncmp(name, "__.SYMDEF", 9) == 0) {
                    /* Little-endian: the byte length of the ranlib entries
                     * (two words each), then the entries. */
                    int wide = strstr(name, "_64") != NULL;
                    unsigned width = wide ? 8 : 4;
                    unsigned long long bytes = 0;
                    if (left >= width)
                        for (int i = (int)width - 1; i >= 0; i--) bytes = (bytes << 8) | body[i];
                    ok = bytes >= 2ULL * width && bytes <= left - width;
                }
            }
        }
        free(d);
    }
    fclose(f);
    return ok;
}

/* #3813: a runtime archive made in the cache directory that could not be
 * published there is linked from where it was made, then removed: at exit,
 * after the link and after whatever ran the program. The cap skips `*.tmp.*`,
 * so one left behind stayed for good. */
static char* g_unpublished_rt[8];
static int g_unpublished_rt_n;

static void ae_remove_unpublished_rt(void) {
    for (int i = 0; i < g_unpublished_rt_n; i++) {
        remove(g_unpublished_rt[i]);
        free(g_unpublished_rt[i]);
    }
    g_unpublished_rt_n = 0;
}

/* Whether `tmp` is now set to be removed at exit. */
static int ae_remove_at_exit(const char* tmp) {
    for (int i = 0; i < g_unpublished_rt_n; i++)
        if (strcmp(g_unpublished_rt[i], tmp) == 0) return 1;
    if (g_unpublished_rt_n == (int)(sizeof(g_unpublished_rt) / sizeof(g_unpublished_rt[0])))
        return 0;
    char* kept = strdup(tmp);
    if (!kept) return 0;
    if (g_unpublished_rt_n == 0) {
        static int registered = 0;
        if (!registered) {
            registered = 1;
            atexit(ae_remove_unpublished_rt);
        }
    }
    g_unpublished_rt[g_unpublished_rt_n++] = kept;
    return 1;
}

/* #3813: what a build without libaether.a links for the runtime: an
 * archive of it in the build cache, compiled once per compiler and flags
 * and reused by every later program, else the objects of this build, else
 * NULL (the link command compiles the sources, as before).
 *
 * The fallback compiled the 119 runtime and std sources for every new
 * program: 10 to 47 s a first build, where linking libaether.a takes about
 * two. The archive is keyed by cache_runtime_key (the compiler's identity,
 * the flags, the sources' content, the tree), so a hit is the runtime these
 * sources, flags and compiler make, and --trace has its own. It is made the
 * way every cache slot is: into `<slot>.tmp.<pid>`, then cache_publish,
 * which leaves a slot another build published first alone, so two first
 * builds at once each link a whole archive. An archive links as libaether.a
 * does: the members a program needs, and no others.
 *
 * Only an archive with a symbol index is published (runtime_archivers says
 * which archivers are tried): a linker selects members by it, and one without
 * links none of them. When no archiver makes one, the objects are linked, as
 * when there is no archiver. */
static char* ae_cached_runtime(const char* cc, const char* rt_cflags) {
    unsigned long long key = cache_runtime_key(cc, rt_cflags, tc.runtime_srcs);
    if (key) init_cache_dir();
    if (!key || !s_cache_dir[0])
        return ae_precompile_runtime_srcs(cc, rt_cflags, tc.runtime_srcs);
    char slot[700];
    snprintf(slot, sizeof(slot), "%s/rt-%016llx.a", s_cache_dir, key);
    if (path_exists(slot)) {
        cache_touch(slot);
        if (tc.verbose) fprintf(stderr, "[cache] runtime: %s (hit)\n", slot);
        return ae_strdup_printf("\"%s\"", slot);
    }
    char* objs = ae_precompile_runtime_srcs(cc, rt_cflags, tc.runtime_srcs);
    if (!objs) return NULL;
    char* ars[4];
    int nar = runtime_archivers(cc, rt_cflags, ars, (int)(sizeof(ars) / sizeof(ars[0])));
    if (nar == 0) {
        if (tc.verbose) fprintf(stderr, "[cache] runtime: no archiver for %s; not cached\n", cc);
        return objs;
    }
    char tmp[800];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", slot, (int)getpid());
    int made = 0;
    for (int i = 0; i < nar; i++) {
        if (!made) {
            remove(tmp);
            char* cmd = ae_strdup_printf("%s rcs \"%s\" %s", ars[i], tmp, objs);
            made = cmd && run_cmd_quiet(cmd) == 0 && path_exists(tmp);
            free(cmd);
            if (made && !ae_archive_has_symbol_index(tmp)) {
                made = 0;
                if (tc.verbose)
                    fprintf(stderr, "[cache] runtime: %s made an archive with no symbol "
                                    "index for its objects\n", ars[i]);
            }
        }
        free(ars[i]);
    }
    if (!made) {
        remove(tmp);
        if (tc.verbose)
            fprintf(stderr, "[cache] runtime: no archive with a symbol index could be made; "
                            "not cached, the objects are linked\n");
        return objs;
    }
    char* link;
    if (cache_publish(tmp, slot) == 0) {
        cache_enforce_limit(slot, 0);
        link = ae_strdup_printf("\"%s\"", slot);
        if (tc.verbose) fprintf(stderr, "[cache] runtime: %s (built)\n", slot);
    } else if (ae_remove_at_exit(tmp)) {
        /* A cache that takes no publish: this build links its own, and it
         * goes once the build is done. */
        link = ae_strdup_printf("\"%s\"", tmp);
        if (tc.verbose)
            fprintf(stderr, "[cache] runtime: %s could not be published; linked from %s\n",
                    slot, tmp);
    } else {
        remove(tmp);
        link = NULL;
    }
    if (!link) return objs;
    free(objs);
    return link;
}

/* Source fallback (no libaether.a): the defines that compile the vendored
 * engines from the MANIFEST sources instead of trusting this box to have the
 * libraries the toolchain's build box had. PCRE2 (#1389) turns
 * aether_pcre2_vendored.c into the full engine and switches aether_regex.c to
 * the in-tree pcre2.h. libfyaml does the same for aether_libfyaml_vendored.c
 * and aether_yaml.c, and needs its public include/ on the path (the library
 * includes <libfyaml.h>), ahead of any system libfyaml's headers (callers
 * put these first on the line, before a -I of the user's), plus the
 * <mach/mach_vm.h> stand-in that zig's macOS headers lack (after every system
 * directory). The -l flags are dropped by the callers: the symbols come from
 * the compiled sources, and a baked-in -lpcre2-8 or -lfyaml fails the link
 * outright on a box without the library.
 *
 * AETHER_HAS_SANDBOX is not a vendored engine but belongs here for the same
 * reason: the Makefile passes it to every runtime source, and
 * aether_sandbox.c compiles to nothing without it, so a fallback build of a
 * program that grants or checks permissions failed to link
 * (aether_sandbox_push undefined). The libraries that stay optional
 * (OpenSSL, zlib, nghttp2, brotli, zstd) get no define: the fallback builds
 * their stubs, and the callers drop their -l flags. */
static const char* ae_vendored_src_defs(void) {
    static char defs[2 * sizeof(tc.root) + 256];
    if (defs[0]) return defs;
    const char* std_dir = tc.dev_mode ? "std" : "share/aether/std";
    snprintf(defs, sizeof(defs),
             "-DAETHER_HAS_SANDBOX "
             "-DAETHER_HAS_PCRE2 -DAETHER_VENDOR_PCRE2 "
             "-DAETHER_HAS_YAML -DAETHER_VENDOR_YAML "
             "-I\"%s/%s/yaml/libfyaml/include\" "
             "-idirafter \"%s/%s/yaml/libfyaml_compat\" ",
             tc.root, std_dir, tc.root, std_dir);
    return defs;
}

/* #4159: a shared runtime built from the runtime's sources, for a build
 * that compiles the runtime from source and asks for --shared-runtime. It
 * ignored the flag: the program linked a static runtime of its own, and so
 * did every --shared-runtime library built the same way, so each had its
 * own scheduler, panic frames and config, which --shared-runtime is there
 * to make one.
 *
 * One per compiler and runtime sources, whatever the program: compiled
 * with the flags a default `ae build` compiles generated C with, and none
 * of the program's (its -O level, cflags, --emit=lib flags), as `make`
 * builds build/shared from libaether.a whatever is later built against
 * it. A library and the programs that import it then link the same one.
 * It is libaether.a's sources compiled into an archive (ae_cached_runtime,
 * position-independent off Windows) and linked whole, as the Makefile's
 * SHARED_RT_LINK does, into `<cache>/rt-<key>.shared/`, the archive's key. */
static char* generated_c_compile_flags(const char* cc, bool optimize, const char* user_cflags);

#ifndef _WIN32
/* The libraries the runtime's own code needs, as the Makefile's
 * AETHER_REQUIRED_LDFLAGS gives the shared runtime: std.audio's backend
 * (frameworks on macOS, where a dylib resolves every symbol at its link).
 * The optional libraries (OpenSSL, zlib and the rest) are stubs in a
 * runtime compiled from source, and PCRE2 and libfyaml are compiled in. */
static const char* ae_src_shared_runtime_libs(void) {
#ifdef AETHER_AUDIO_LIBS
    return AETHER_AUDIO_LIBS;
#else
    return "";
#endif
}
#endif

static char* ae_src_shared_runtime_flags(const char* cc) {
    char* gen = generated_c_compile_flags(cc, true, "");
    if (!gen) return NULL;
#ifdef _WIN32
    char* f = ae_strdup_printf("%s %s %s", ae_vendored_src_defs(), gen, tc_include_flags());
#else
    char* f = ae_strdup_printf("%s %s -fPIC %s %s", ae_vendored_src_defs(), gen, tc_include_flags(),
                               macos_homebrew_flags(0));
#endif
    free(gen);
    return f;
}

/* The compiler the build drives, as build_gcc_cmd chooses it. */
static const char* ae_src_shared_runtime_cc(void) {
#ifdef _WIN32
    return find_gcc_windows(false) ? s_gcc_cmd : NULL;
#else
    return posix_driven_cc();
#endif
}

static int ae_src_shared_runtime_dir(char* dir, size_t dcap) {
    const char* cc = ae_src_shared_runtime_cc();
    if (!cc) return 0;
    char* flags = ae_src_shared_runtime_flags(cc);
    if (!flags) return 0;
    unsigned long long key = cache_runtime_key(cc, flags, tc.runtime_srcs);
    free(flags);
    if (!key) return 0;
    init_cache_dir();
    if (!s_cache_dir[0]) return 0;
    snprintf(dir, dcap, "%s/rt-%016llx.shared", s_cache_dir, key);
    return 1;
}

/* Builds it when the cache has none. 0 when it could not be made, said. */
static int ae_build_src_shared_runtime(const char* cc) {
    char dir[1024];
    if (!ae_src_shared_runtime_dir(dir, sizeof(dir))) {
        fprintf(stderr, "Error: --shared-runtime: no build cache to keep the shared runtime "
                        "compiled from source in\n");
        return 0;
    }
    char* file = ae_path_printf("%s/%s", dir, ae_shared_runtime_file_name());
    if (!file) return 0;
    if (path_exists(file)) {
        if (tc.verbose) fprintf(stderr, "[cache] shared runtime: %s (hit)\n", dir);
        free(file);
        return 1;
    }
    free(file);
    char* flags = ae_src_shared_runtime_flags(cc);
    char* ar = flags ? ae_cached_runtime(cc, flags) : NULL;
    free(flags);
    if (!ar) {
        fprintf(stderr, "Error: --shared-runtime: the runtime could not be compiled from source\n");
        return 0;
    }
    /* Linked under its own name in a directory of its own, then the
     * directory is moved into place: the import library a Windows link
     * writes names the DLL it was linked as. */
    char* tmp = ae_path_printf("%s.tmp.%d", dir, (int)getpid());
    if (!tmp) { free(ar); return 0; }
    ae_remove_tree(tmp);
    mkdirs(tmp);
    /* An archive is linked whole; objects, when no archive could be made,
     * are linked as they are. */
    size_t al = strlen(ar);
    int is_archive = al > 3 && ar[0] == '"' && strcmp(ar + al - 3, ".a\"") == 0;
#ifdef _WIN32
    char* cmd = ae_strdup_printf(
        "%s -shared -o \"%s/aether.dll\" -Wl,--out-implib,\"%s/libaether.dll.a\" %s%s%s "
        "-static -lm -pthread %s",
        cc, tmp, tmp, is_archive ? "-Wl,--whole-archive " : "", ar,
        is_archive ? " -Wl,--no-whole-archive" : "", AETHER_WIN_SYSTEM_LIBS);
#elif defined(__APPLE__)
    char* cmd = ae_strdup_printf(
        "%s -dynamiclib -install_name @rpath/libaether.dylib -o \"%s/libaether.dylib\" %s%s "
        "-lm -pthread %s %s",
        cc, tmp, is_archive ? "-Wl,-force_load," : "", ar, ae_src_shared_runtime_libs(),
        macos_homebrew_flags(1));
#else
    char* cmd = ae_strdup_printf(
        "%s -shared -Wl,-soname,libaether.so -o \"%s/libaether.so\" %s%s%s -lm -pthread %s",
        cc, tmp, is_archive ? "-Wl,--whole-archive " : "", ar,
        is_archive ? " -Wl,--no-whole-archive" : "", ae_src_shared_runtime_libs());
#endif
    free(ar);
    int ok = cmd && run_cmd(cmd) == 0;
    free(cmd);
    if (ok) {
        char* made = ae_path_printf("%s/%s", tmp, ae_shared_runtime_file_name());
        ok = made && path_exists(made);
        free(made);
    }
    if (!ok) {
        ae_remove_tree(tmp);
        free(tmp);
        fprintf(stderr, "Error: --shared-runtime: the shared runtime could not be linked from "
                        "the runtime compiled from source\n");
        return 0;
    }
    /* Another build may have published one first: it is the same. */
    if (rename(tmp, dir) != 0) ae_remove_tree(tmp);
    free(tmp);
    char* file2 = ae_path_printf("%s/%s", dir, ae_shared_runtime_file_name());
    ok = file2 && path_exists(file2);
    free(file2);
    if (tc.verbose && ok) fprintf(stderr, "[cache] shared runtime: %s (built)\n", dir);
    if (!ok) fprintf(stderr, "Error: --shared-runtime: %s could not be published\n", dir);
    return ok;
}

#ifdef __APPLE__
/* A program built here runs here. With MACOSX_DEPLOYMENT_TARGET unset, Apple's
 * toolchain targets the SDK's macOS, which a Command Line Tools or Xcode
 * install often leaves behind the running OS; Homebrew builds its dylibs for
 * the running OS, and ld then warns on every link ("building for macOS-27.0,
 * but linking with dylib ... built for newer version 27.2"). The warning goes
 * to the build's stderr, so it lands in the output of `ae run`. Default the
 * target to the running OS's major.minor; a value the caller set wins, so a
 * build that deliberately targets an older macOS keeps doing so. Native
 * builds only: the zig cross path names its own target. */
static bool running_macos_target(char* out, size_t size) {
    char ver[64];
    size_t len = sizeof(ver);
    if (sysctlbyname("kern.osproductversion", ver, &len, NULL, 0) != 0) return false;
    int major = 0, minor = 0;
    if (sscanf(ver, "%d.%d", &major, &minor) < 1 || major < 11) return false;
    snprintf(out, size, "%d.%d", major, minor);
    return true;
}

static void default_macos_deployment_target(void) {
    if (getenv("MACOSX_DEPLOYMENT_TARGET")) return;
    char target[32];
    if (running_macos_target(target, sizeof(target)))
        setenv("MACOSX_DEPLOYMENT_TARGET", target, 0);
}
#endif

#ifdef __FreeBSD__
/* The link libraries of std.casper (libaether.a always carries
 * aether_casper.o, which calls cap_init, cap_getpwnam, cap_sysctlbyname and
 * cap_getaddrinfo), found on the machine ae runs on, so a release ae built
 * on another machine links a Casper program as a source build does.
 * Each library is "-l<name>" where the unversioned lib<name>.so a linker
 * looks for exists, else the versioned lib<name>.so.N file itself:
 * GhostBSD ships only the versioned files for these (no .so links, and a
 * different N per library: libcap_sysctl is .so.2, its siblings .so.1), so
 * "-lcasper" does not resolve there. cap_getaddrinfo is in libcap_net, and
 * in libcap_dns where that is all there is (FreeBSD 12 and older). A
 * library that is nowhere is left out, and the link says which symbol is
 * missing. */
static bool casper_lib_flag(const char* name, char* out, size_t size) {
    static const char* const dirs[] = { "/usr/lib", "/lib" };
    char path[256];
    size_t i;
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), "%s/lib%s.so", dirs[i], name);
        if (access(path, R_OK) == 0) {
            snprintf(out, size, "-l%s", name);
            return true;
        }
    }
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        glob_t g;
        snprintf(path, sizeof(path), "%s/lib%s.so.*", dirs[i], name);
        if (glob(path, 0, NULL, &g) == 0) {
            snprintf(out, size, "%s", g.gl_pathv[0]);
            globfree(&g);
            return true;
        }
        globfree(&g);
    }
    return false;
}

static void freebsd_casper_libs(char* out, size_t size) {
    static const char* const names[] = { "casper", "cap_pwd", "cap_sysctl", "cap_net", "cap_dns" };
    size_t len = 0, i;
    bool have_net = false;
    out[0] = '\0';
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char flag[300];
        if (!strcmp(names[i], "cap_dns") && have_net) continue;
        if (!casper_lib_flag(names[i], flag, sizeof(flag))) continue;
        if (!strcmp(names[i], "cap_net")) have_net = true;
        if (len + strlen(flag) + 2 > size) break;
        len += (size_t)snprintf(out + len, size - len, "%s%s", len ? " " : "", flag);
    }
}
#endif

/* #3812: the flags generated C is compiled with by compiler `cc`, malloc'd
 * (NULL, unsaid, when memory runs out): the optimisation level and the
 * language (-fwrapv), the GCC inlining budget, the hardening defines, the
 * user's cflags after those so theirs win, and what follows them on every
 * line (the AVX stack workaround on Windows, --trace, Clang's bracket
 * depth). The executable's compile step and --emit=obj both take them from
 * here; the object was compiled with none of them, so signed overflow was
 * undefined in the object and defined in the executable.
 *
 * The line carries -pipe, and must carry -Wformat as opt_flags does: the
 * -pipe path once hardcoded its own string and dropped it, so the C
 * compiler's printf-family checks never ran on a normal build (#1252).
 * Coverage, profile and size builds take opt_flags' string as it is.
 * Windows has it too (#3837): GCC, Clang and zig cc all take it, the
 * tree's own Windows make passes it, and without it each stage of a
 * compile went through a temporary file (5 to 20 ms of a hello build). */
static char* generated_c_compile_flags(const char* cc, bool optimize, const char* user_cflags) {
    const char* base_opt = (g_coverage || g_profile || g_size)
                          ? opt_flags(optimize)
                          : (optimize ? "-O2 -pipe -Wformat" AETHER_WRAP_CFLAGS
                                      : "-O0 -g -pipe -Wformat" AETHER_WRAP_CFLAGS);
#ifdef _WIN32
    const char* avx = win_avx_stack_flags(s_gcc_cmd, user_cflags);
#else
    const char* avx = "";
#endif
    return ae_strdup_printf("%s%s%s%s%s%s%s%s%s", base_opt, ae_stack_check_cflags(),
                            gcc_inline_budget_flags(cc, optimize),
                            harden_cflags(optimize), user_cflags[0] ? " " : "", user_cflags,
                            avx, g_trace ? " -DAETHER_TRACE" : "", bracket_depth_flags(cc));
}

/* Whether this build compiles the runtime from source, for its cache key,
 * which is made before the compile line: when there is no libaether.a, under
 * --trace, and when archive_crt_check refuses the archive for its C runtime.
 * That decision is the build's own: the archive's compiler with no cflags
 * links it, a decision an earlier build made for this compiler, record and
 * cflags is read back (cache_crt_decision_get), and otherwise the compiler is
 * found and asked now, as build_gcc_cmd would a moment later. */
int ae_runtime_from_source(void) {
    while (tc.has_lib) {
        char name[64];
        int mingw;
        unsigned long long built_by;
        if (!cache_crt_record_read(name, sizeof(name), &mingw, &built_by)) return 0;
        if (built_by && !get_cflags()[0] && built_by == cache_c_compiler_id()) return 0;
        int known = cache_crt_decision_get();
        if (known == 0) return 0;
        /* Refused before (#4013): another runtime's archive, if the
         * toolchain carries one, is decided the same way; the check moves
         * back to the first when none is left. */
        if (known > 0) {
            if (archive_next_variant()) continue;
            if (s_lib_first[0]) snprintf(tc.lib, sizeof(tc.lib), "%s", s_lib_first);
            break;
        }
        {
            const char* cc = NULL;
#ifdef _WIN32
            if (find_gcc_windows(false)) cc = s_gcc_cmd;
#else
            cc = posix_driven_cc();
#endif
            if (!cc) return 0;
            archive_crt_check(cc);
            if (tc.has_lib) return 0;
        }
    }
    return 1;
}

void build_gcc_cmd(char* cmd, size_t size,
                          const char* c_file, const char* out_file,
                          bool optimize, const char* extra_files) {
    const char* link_flags = get_link_flags();
    // Module-declared native deps from `@link`, via the generated C's
    // `// aether-link:` header (#1549). Empty when nothing in the import
    // closure declares one, which is the common case.
    unsigned required_libs;
    const char* ae_link = get_aether_link_flags(c_file, &required_libs);
    /* The modules' @pkg_config --libs, after their @link flags. */
    const char* mod_libs = get_aether_module_libs(c_file);
    if (!mod_libs) {
        set_failing_cmd(cmd, size);
        return;
    }
    if (ae_link && mod_libs[0]) {
        static char* joined = NULL;
        free(joined);
        joined = ae_strdup_printf("%s%s%s", ae_link, ae_link[0] ? " " : "", mod_libs);
        ae_link = joined;
    }
    // The --extra / extra_sources files, then the C files the modules of the
    // closure ship (`@source`, #2125) from the `// aether-source:` lines.
    const char* ae_sources = get_aether_source_files(c_file);
    /* When a module declares @cflags or @pkg_config for the C it ships, its
     * @source files compile apart, each with its own module's flags and no
     * other's (compile_module_sources_apart); the generated C and the
     * --extra files keep every module's flags, since the generated C
     * compiles the modules' @c_include headers. Programs whose modules
     * declare none build as before, on one command. */
    int scoped_sources = ae_sources && ae_sources[0] && has_source_flags_lines(c_file);
    char* scoped_srcs = scoped_sources ? strdup(ae_sources) : NULL;
    char* src_include_dirs = scoped_sources ? get_aether_include_dirs(c_file) : NULL;
    if (scoped_sources && (!scoped_srcs || !src_include_dirs)) {
        fprintf(stderr, "Error: out of memory reading the modules' @source files.\n");
        set_failing_cmd(cmd, size);
        return;
    }
    /* -I for each module that declared a `@c_include` (#1986). */
    const char* ae_includes = get_aether_include_flags(c_file);
    if (!ae_link || !ae_sources || !ae_includes) {   /* out of memory, said */
        set_failing_cmd(cmd, size);
        return;
    }
    const char* extra = merge_source_lists(extra_files, ae_sources);
    if (!extra) {   /* out of memory, said */
        set_failing_cmd(cmd, size);
        return;
    }
    /* What the include-flag choice reads: the sources, before module ones
     * are swapped for their objects. */
    const char* include_scan_extra = extra;
    char* scoped_extra = NULL;

    // User cflags from aether.toml apply to every build path — `ae build`,
    // `ae run`, and any internal invocation. Previously they were gated
    // behind `optimize` (only the release path picked them up), which
    // meant `-D<feature>` flags and warning-suppression that extern C
    // shims relied on silently broke `ae run`.
    const char* user_cflags = get_cflags();

    // Append aether_config.c to the compile when building a lib so the
    // aether_config_* accessors are bundled into the .so or DLL (a Windows
    // DLL had none of them: this sat in the POSIX branch only). The .c file
    // lives in runtime/ under dev mode and in include/aether/runtime/
    // (or similar) on installed toolchains.
    // config_c wraps `candidate` in ` "..."` — sized one tier up so
    // gcc's -Wformat-truncation heuristic doesn't fire on the
    // wrapper bytes (snprintf would truncate safely either way).
    char config_c[2056] = "";
    if (g_emit_lib) {
        char candidate[2048];
        /* src_root: this is a SOURCE path, and it is not inside a dev_mode
         * branch, so a bare tc.root silently found nothing on an installed
         * tree — the same defect as the wasm list, reached from --emit=lib.
         * It failed quietly here (path_exists simply returns false and the
         * config TU is omitted) rather than loudly as emcc did. */
        snprintf(candidate, sizeof(candidate), "%s/runtime/aether_config.c", tc.src_root);
        if (path_exists(candidate)) {
            snprintf(config_c, sizeof(config_c), " \"%s\"", candidate);
        }
    }

#ifdef _WIN32
    // Ensure GCC is available (auto-downloads WinLibs on first run if needed).
    if (!ensure_gcc_windows()) {
        set_failing_cmd(cmd, size);  // will fail; error already printed
        return;
    }
    /* Before anything below reads tc.has_lib: the archive is linked only
     * when its C runtime is this compiler's (#3813). */
    archive_crt_check(s_gcc_cmd);
    // Windows (MinGW): no -pthread (Win32 threads via aether_thread.h), no -lm (CRT).
    // -lws2_32 is required for Winsock2 (aether_http/net always compiled into runtime).
    // -lcrypt32 -lgdi32 -luser32 -ladvapi32 -lbcrypt are required when OpenSSL
    // is linked — static libssl/libcrypto pull in Win Crypto/GDI/Advapi
    // symbols. Always included so the link succeeds regardless of whether
    // the user's build ends up pulling OpenSSL in via std.net / std.cryptography.
    // openssl_libs / zlib_libs are baked in at `ae` build time from pkg-config
    // (same handling as the POSIX branch below); empty strings when the
    // library wasn't detected, in which case the stdlib wrappers fall into
    // their "unavailable" stubs at runtime.
    // -static links libwinpthread/libgcc into the binary so it runs without MinGW DLLs.
    // s_gcc_cmd quotes the compiler in case its path contains spaces.
#ifdef AETHER_OPENSSL_LIBS
    const char* openssl_libs = (required_libs & LINK_OPENSSL) ? AETHER_OPENSSL_LIBS : "";
#else
    const char* openssl_libs = "";
#endif
#ifdef AETHER_ZLIB_LIBS
    const char* zlib_libs = (required_libs & LINK_ZLIB) ? AETHER_ZLIB_LIBS : "";
#else
    const char* zlib_libs = "";
#endif
#ifdef AETHER_NGHTTP2_LIBS
    /* libnghttp2 powers the HTTP/2 server-side path (#260 Tier 2).
     * Empty when the build didn't detect nghttp2 — the server
     * surface stays valid (http_server_set_h2 returns the
     * "unavailable" sentinel) but the link doesn't pull the lib. */
    const char* nghttp2_libs = (required_libs & LINK_NGHTTP2) ? AETHER_NGHTTP2_LIBS : "";
#else
    const char* nghttp2_libs = "";
#endif
#ifdef AETHER_PCRE2_LIBS
    /* libpcre2-8 powers std.regex. Empty when not detected; the
     * std.regex surface stays valid and every entry point returns
     * a clean "built without libpcre2-8" via regex.last_error(). */
    const char* pcre2_libs = (required_libs & LINK_PCRE2) ? AETHER_PCRE2_LIBS : "";
#else
    const char* pcre2_libs = "";
#endif
#ifdef AETHER_BROTLI_LIBS
    /* libbrotlienc and libbrotlidec power std.brotli. Empty when not
     * detected, and that emptiness is load-bearing: a box without the
     * libraries must not get a -lbrotlienc it cannot resolve. The std.brotli surface stays valid and
     * reports "brotli unavailable". */
    const char* brotli_libs = (required_libs & LINK_BROTLI) ? AETHER_BROTLI_LIBS : "";
#else
    const char* brotli_libs = "";
#endif
#ifdef AETHER_ZSTD_LIBS
    /* libzstd powers std.zstd. Empty when not detected, and that emptiness is
     * load-bearing: a box without the library must not be handed a -lzstd it
     * cannot resolve. */
    const char* zstd_libs = (required_libs & LINK_ZSTD) ? AETHER_ZSTD_LIBS : "";
#else
    const char* zstd_libs = "";
#endif
    /* Source-fallback (no libaether.a): compile the VENDORED pcre2
     * engine (#1389) and libfyaml instead of trusting this box to have the
     * libraries the toolchain's build box had; see ae_vendored_src_defs.
     * Previously this path compiled aether_regex.c with no feature
     * define at all, silently stubbing std.regex even on boxes WITH
     * libpcre2-8 — the vg-incident failure mode. */
    const char* vendored_src_defs = "";
    if (!tc.has_lib) {
        vendored_src_defs = ae_vendored_src_defs();
        pcre2_libs = "";
        /* The runtime is compiled without AETHER_HAS_OPENSSL and the
         * rest; see fallback_lib_if_links. */
        openssl_libs = fallback_lib_if_links(s_gcc_cmd, "-static", openssl_libs, "openssl");
        zlib_libs = fallback_lib_if_links(s_gcc_cmd, "-static", zlib_libs, "zlib");
        nghttp2_libs = fallback_lib_if_links(s_gcc_cmd, "-static", nghttp2_libs, "nghttp2");
        brotli_libs = fallback_lib_if_links(s_gcc_cmd, "-static", brotli_libs, "brotli");
        zstd_libs = fallback_lib_if_links(s_gcc_cmd, "-static", zstd_libs, "zstd");
    }
#ifdef AETHER_AUDIO_LIBS
    /* std.audio's vendored miniaudio backend link flags (pthread/dl/m on
     * Linux, audio frameworks on macOS). Empty on platforms without them. */
    const char* audio_libs = AETHER_AUDIO_LIBS;
#else
    const char* audio_libs = "";
#endif
#ifdef AETHER_YAML_LIBS
    const char* yaml_libs = (required_libs & LINK_YAML) ? AETHER_YAML_LIBS : "";
#else
    const char* yaml_libs = "";
#endif
    /* The source fallback compiles the vendored libfyaml (above). */
    if (!tc.has_lib) yaml_libs = "";
    char* opt;   /* the flags, with user cflags of any length (#2534) */
    /* --emit=lib: a DLL. -shared, and --export-all-symbols (#993) because
     * GCC's auto-export switches off the moment any symbol carries an
     * explicit __declspec(dllexport) (an --extra shim, say), and the
     * `aether_<name>` catalog exports then vanish from the DLL. This lived
     * only in the POSIX branch below, under an #ifdef _WIN32 that can never
     * be true there, so a native `ae build --emit=lib` linked an executable
     * and failed with "undefined reference to WinMain". -static stays: the
     * DLL carries its own libgcc/libwinpthread, like the executables. */
    const char* lib_defines = (g_emit_lib && !g_emit_exe)
        /* #2297: aether_lib_meta is emitted weak so N --emit=lib TUs can
         * share one link (#1590), but PE cannot export a weak definition
         * (--export-all-symbols skips it; an explicit dllexport is "symbol
         * wrong type"), so no Windows DLL ever exported its catalog. A DLL
         * `ae` links is one TU: make the definition strong.
         *
         * #2547: the same holds for every @c_callback definition, emitted
         * weak (AETHER_WEAK_DEF) so two TUs carrying one module can share a
         * link. A C host binds a @c_callback by name, which is the point of
         * the annotation, yet GetProcAddress found none in a Windows DLL:
         * std.http.script_gateway could not reach a script's
         * aether_script_handle. Strong here too, for the same one-TU reason. */
        ? "-DAETHER_LIB_META_WEAK= -DAETHER_WEAK_DEF= -DAETHER_NO_LIB_MAIN " : "";
    /* The link side, then the compile flags --emit=obj compiles with too. */
    char* compile_flags = generated_c_compile_flags(s_gcc_cmd, optimize, user_cflags);
    opt = compile_flags ? ae_strdup_printf("-static %s%s%s %s",
                                           lib_defines[0] ? "-shared -Wl,--export-all-symbols " : "",
                                           lib_defines, harden_ldflags(),
                                           compile_flags)
                        : NULL;
    if (compile_flags && scoped_sources) {
        scoped_extra = scoped_source_list(s_gcc_cmd, compile_flags, "", c_file, extra_files,
                                          scoped_srcs, src_include_dirs);
        if (!scoped_extra) { free(compile_flags); free(opt); set_failing_cmd(cmd, size); return; }
        extra = scoped_extra;
    }
    if (!opt) {
        free(compile_flags);
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        set_failing_cmd(cmd, size);
        return;
    }
    /* The program's C, or its units compiled here (#4174). */
    char* unit_flags = ae_strdup_printf("%s%s %s %s", lib_defines, compile_flags,
        tc.has_lib ? program_include_flags(s_gcc_cmd, c_file, include_scan_extra, config_c,
                                           user_cflags, ae_includes)
                   : tc_include_flags(), ae_includes);
    free(compile_flags);
    char* c_arg = unit_flags ? generated_c_link_arg(s_gcc_cmd, unit_flags, c_file) : NULL;
    free(unit_flags);
    if (!c_arg) { free(opt); set_failing_cmd(cmd, size); return; }
    /* See AETHER_WIN_SYSTEM_LIBS: one list, shared with `ae cflags --libs`
     * so the two cannot drift apart again. */
    const char* win_link_libs = AETHER_WIN_SYSTEM_LIBS;
    /* contrib.sqlite and contrib.xmp with no archive here: compile them
     * (see vendored_sqlite_link, vendored_xmp_link). */
    ae_link = vendored_sqlite_link(s_gcc_cmd, ae_link, user_cflags);
    if (!ae_link) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
    ae_link = vendored_xmp_link(s_gcc_cmd, ae_link, user_cflags);
    if (!ae_link) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
    char lib_dir[1024];
    if (tc.has_lib) {
        strncpy(lib_dir, tc.lib, sizeof(lib_dir) - 1);
        lib_dir[sizeof(lib_dir) - 1] = '\0';
        char* bs = strrchr(lib_dir, '\\');
        char* fs = strrchr(lib_dir, '/');
        char* slash = (!bs) ? fs : (!fs) ? bs : (bs > fs ? bs : fs);
        if (slash) *slash = '\0';
        // -L<lib_dir>/contrib so `@link("-laether_sqlite ...")` resolves the
        // veneer archive `make contrib` builds there. Same dev-layout path
        // host_bridge_a_path() already searches for host bridges.
        //
        // Emitted ONLY when the directory exists. GNU ld ignores a missing -L
        // silently, but macOS ld warns ("search path ... not found"), and that
        // warning reaches stdout and corrupts every test that compares exact
        // program output. `make contrib` is optional, so on a tree that never
        // ran it the path is legitimately absent.
        char contrib_L[1100];
        char contrib_dir[1050];
        snprintf(contrib_dir, sizeof(contrib_dir), "%s/contrib", lib_dir);
        if (dir_exists(contrib_dir))
            snprintf(contrib_L, sizeof(contrib_L), "-L\"%s\" ", contrib_dir);
        else
            contrib_L[0] = '\0';
        /* The application manifest (#2077): the resource object the build
         * left beside libaether.a declares the UTF-8 process code page, so
         * the program's narrow CRT and Win32 calls read its UTF-8 strings
         * as UTF-8. Linked when present; a toolchain built without windres
         * (the zig cross build) has none and its programs keep the legacy
         * code page. */
        char manifest_obj[1100];
        char manifest_path[1050];
        snprintf(manifest_path, sizeof(manifest_path), "%s/aether_manifest.o", lib_dir);
        if (path_exists(manifest_path))
            snprintf(manifest_obj, sizeof(manifest_obj), "\"%s\" ", manifest_path);
        else
            manifest_obj[0] = '\0';
        /* g_host_bridge_link mirrors the POSIX branch below: without it the
         * bridge archive was found, reported, and then never passed to the
         * linker, so a bridge import failed with undefined symbols while the
         * .a sat in build/contrib. */
        const char* rt_arg = ae_runtime_link_arg();
        if (!rt_arg) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
        int w = snprintf(cmd, size,
            "%s %s %s %s %s%s %s %s-L\"%s\" %s%s%s %s -o \"%s\" %s %s %s %s %s %s %s %s %s %s %s",
            s_gcc_cmd, opt, program_include_flags(s_gcc_cmd, c_file, include_scan_extra, config_c, user_cflags, ae_includes), ae_includes, c_arg, config_c, extra, manifest_obj, lib_dir, contrib_L, g_host_bridge_link, binimport_link(), rt_arg, out_file, openssl_libs, zlib_libs, nghttp2_libs, pcre2_libs, brotli_libs, zstd_libs, audio_libs, yaml_libs, win_link_libs, ae_link, link_flags);
        if (w >= (int)size) {
            cmd_too_long(cmd, size, w);
        }
    } else {
        if (!ae_runtime_srcs_ready()) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
        /* The runtime archive this compiler and these flags made before (#3813),
         * else (#2757) the runtime sources compiled to objects in parallel, when
         * that can be done; else the sources, compiled by this command. */
        char* rt_objs = NULL;
        if (!g_emit_obj && !g_emit_csrc) {
            /* The vendored defines first: their -I has to come ahead of
             * any other include directory (see ae_vendored_src_defs). The
             * program's module flags (ae_includes: @c_include directories,
             * @cflags, @pkg_config) are not the runtime's: libaether.a is
             * built without them, and a module's @cflags reach only its own
             * sources and the program's C. In the key they gave every set
             * of imports its own, byte-identical archive (#4155). */
            if (g_shared_runtime) {
                /* #4159: the shared runtime built from these sources. */
                const char* sh = ae_build_src_shared_runtime(s_gcc_cmd) ? ae_runtime_link_arg() : NULL;
                if (!sh || !(rt_objs = strdup(sh))) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
            } else {
                char* rt_cflags = ae_strdup_printf("%s %s %s", vendored_src_defs, opt,
                                                   tc_include_flags());
                if (rt_cflags) rt_objs = ae_cached_runtime(s_gcc_cmd, rt_cflags);
                free(rt_cflags);
            }
        }
        /* Order matters, same as the POSIX branch: the host-bridge .a
         * references runtime symbols defined in tc.runtime_srcs, so it must
         * come BEFORE that source list on the command line.
         *
         * The binary imports' DLLs are linked here too, as they are against
         * the archive above and in the POSIX source fallback. Left out, a
         * program that imports a library (`ae build --lib lib app.ae`) failed
         * with an undefined reference to every aether_<lib>_* it calls
         * whenever the runtime is compiled from source: under --trace, and
         * on every build with a compiler whose C runtime is not the
         * archive's (the release's archive and a newer MSYS2 GCC). */
        int w = snprintf(cmd, size,
            "%s %s%s %s %s %s%s %s %s%s %s -o \"%s\" %s %s %s %s %s %s %s %s %s %s %s",
            s_gcc_cmd, vendored_src_defs, opt, tc_include_flags(), ae_includes, c_arg, config_c, extra, g_host_bridge_link, binimport_link(), rt_objs ? rt_objs : tc.runtime_srcs, out_file, openssl_libs, zlib_libs, nghttp2_libs, pcre2_libs, brotli_libs, zstd_libs, audio_libs, yaml_libs, win_link_libs, ae_link, link_flags);
        free(rt_objs);
        if (w >= (int)size) {
            cmd_too_long(cmd, size, w);
        }
    }
#else
    // POSIX (Linux/macOS): -pthread for POSIX threads, -lm for math
    // C-backend compiler: honor $AE_CC then $CC (mirrors the Makefile's CC=),
    // else default to gcc. C-backend only; aetherc selection is untouched.
    const char* cc = c_backend_env_override();
    if (cc) {
        // Pre-flight the chosen compiler. CC may carry flags ("gcc -m32"), so
        // resolve only its first token via `command -v`.
        char first[256];
        size_t n = strcspn(cc, " \t");
        if (n >= sizeof(first)) n = sizeof(first) - 1;
        snprintf(first, sizeof(first), "%.*s", (int)n, cc);
        char probe[512];
        snprintf(probe, sizeof(probe), "command -v %s >/dev/null 2>&1", first);
        if (system(probe) != 0) {
            fprintf(stderr, "Error: C compiler '%s' (from $%s) not found.\n",
                    first, (getenv("AE_CC") && *getenv("AE_CC")) ? "AE_CC" : "CC");
            set_failing_cmd(cmd, size);
            return;
        }
    } else {
        // No $AE_CC/$CC override: prefer `gcc`, but fall back to the POSIX
        // `cc` when gcc is absent. FreeBSD/macOS ship no gcc at all — the
        // system compiler is `cc` (-> clang) — so defaulting hard to "gcc"
        // made `ae build` fail out of the box there even though `cc` works
        // (asks/install-sh-picks-bsd-make-on-freebsd.md, ask 4). `cc` is gcc
        // on Linux and clang on FreeBSD/macOS, so this is a no-op where gcc
        // exists and a fix where it doesn't.
        if (system("command -v gcc >/dev/null 2>&1") == 0) {
            cc = "gcc";
        } else if (system("command -v cc >/dev/null 2>&1") == 0) {
            cc = "cc";
        } else {
            fprintf(stderr, "Error: no C compiler found (looked for gcc, then cc).\n");
            fprintf(stderr, "Set $CC to your compiler, or install one:\n");
#ifdef __APPLE__
            fprintf(stderr, "  Xcode Command Line Tools: xcode-select --install\n");
#else
            fprintf(stderr, "  Debian/Ubuntu: sudo apt install gcc\n");
            fprintf(stderr, "  Fedora:        sudo dnf install gcc\n");
            fprintf(stderr, "  FreeBSD:       cc ships with the base system\n");
#endif
            snprintf(cmd, size, "false");
            return;
        }
    }
    /* Before anything below reads tc.has_lib: the archive is linked only
     * when its C runtime is this compiler's (#3813). */
    archive_crt_check(cc);
#ifdef __APPLE__
    default_macos_deployment_target();
#endif
    /* contrib.sqlite and contrib.xmp with no archive here: compile them
     * (see vendored_sqlite_link, vendored_xmp_link). */
    ae_link = vendored_sqlite_link(cc, ae_link, user_cflags);
    if (!ae_link) { set_failing_cmd(cmd, size); return; }
    ae_link = vendored_xmp_link(cc, ae_link, user_cflags);
    if (!ae_link) { set_failing_cmd(cmd, size); return; }
    char* opt;   /* the flags, with user cflags of any length (#2534) */
    // --emit=lib adds -fPIC -shared so the output is loadable via dlopen.
    // --emit=both (exe + lib from one source) is not supported by this
    // helper — the caller should invoke it twice with different modes,
    // or a future refactor can produce both artifacts in one gcc call.
    //
    // #993: on Windows/MinGW also pass -Wl,--export-all-symbols so the
    // `aether_<name>` / @c_callback catalog exports are visible in the .dll
    // regardless of GCC's auto-export heuristic — which silently flips OFF the
    // moment any symbol (e.g. an --extra C shim) carries an explicit
    // __declspec(dllexport). On ELF/Mach-O the catalog symbols are exported by
    // default visibility, so the flag is Windows-only.
    /* -DAETHER_NO_LIB_MAIN: a library-family build of a program carries a
     * weak C main() for whoever links the OBJECT into an executable (see
     * emit_lib_weak_main in codegen.c); a shared library ae links itself has
     * no use for one, and should not export an entry point. */
    /* #3481: a library that carries its own runtime runs on it. On ELF a
     * program linked -rdynamic exports its runtime, and the library's calls
     * into its own copy bound to the program's instead (interposition): the
     * library's code ran on a runtime it was not made for, of another
     * version across releases, which its runtime ABI check refuses.
     * -Bsymbolic binds a library's references to what it defines itself,
     * as macOS's two-level namespace and Windows' PE always have; it still
     * exports them, for a C host. A --shared-runtime library defines no
     * runtime of its own, and keeps binding to the one it shares. */
#if !defined(__APPLE__)
    const char* emit_lib_flags = "";
    if (g_emit_lib && !g_emit_exe) {
        static char* named = NULL;
        free(named);
        named = ae_path_printf("-fPIC -shared %s%s-DAETHER_NO_LIB_MAIN ",
                               g_shared_runtime ? "" : "-Wl,-Bsymbolic ", ae_soname_flag(out_file));
        emit_lib_flags = named;
    }
#else
    const char* emit_lib_flags = (g_emit_lib && !g_emit_exe) ? "-fPIC -shared -DAETHER_NO_LIB_MAIN " : "";
#endif
    /* The link-side flags ride in the same blob: gcc accepts -Wl,... anywhere
     * on the line, and threading them through four separate link-command
     * format strings would be four places to forget. */
    const char* harden_link = g_emit_obj || g_emit_csrc ? "" : harden_ldflags();
    /* Position independence, for executables only: -pie and -shared are
     * mutually exclusive, and an object file is linked later by someone else.
     * macOS and Windows produce relocatable images already. */
#if defined(_WIN32) || defined(__APPLE__)
    const char* harden_pie = "";
#else
    const char* harden_pie = (g_emit_exe && !g_emit_lib && !g_emit_obj && !g_emit_csrc)
                             ? " -fPIE -pie" : "";
#endif
    /* --size link flags. --strip-all drops the symbol table and any debug
     * sections that survived compilation; --gc-sections drops what nothing
     * reaches. Both are link-time, so they apply to the runtime and stdlib
     * objects too -- which is where the bulk of a library artifact comes
     * from. Not applied to --emit=obj or --emit=csrc: neither links, and
     * stripping an object file would remove the symbols whoever links it
     * next needs. */
    /* Apple's ld is not GNU ld: --strip-all and --gc-sections are
     * "unknown options" there. The equivalents are -x (strip local symbols;
     * -S would also drop debug info, which -g0 already prevents) and
     * -dead_strip. Same platform split harden_ldflags already makes. */
#if defined(__APPLE__)
    const char* size_link_flags = " -Wl,-x -Wl,-dead_strip";
#else
    const char* size_link_flags = " -Wl,--strip-all -Wl,--gc-sections";
#endif
    const char* size_link = (g_size && !g_emit_obj && !g_emit_csrc)
                            ? size_link_flags : "";
    /* The link side, then the compile flags --emit=obj compiles with too. */
    char* compile_flags = generated_c_compile_flags(cc, optimize, user_cflags);
    opt = compile_flags ? ae_strdup_printf("%s%s%s%s %s", emit_lib_flags, harden_link, harden_pie,
                                           size_link, compile_flags)
                        : NULL;
    if (compile_flags && scoped_sources) {
        /* As position independent as what they are linked into, as the
         * program's own units are below: a compiler that does not make PIE
         * by default (FreeBSD's, unlike Ubuntu's gcc) gave a module's C
         * absolute relocations the -pie link then refused. */
        const char* pic = (g_emit_lib && !g_emit_exe) ? "-fPIC "
                        : harden_pie[0] ? "-fPIE " : "";
        scoped_extra = scoped_source_list(cc, compile_flags, pic, c_file, extra_files,
                                          scoped_srcs, src_include_dirs);
        if (!scoped_extra) { free(compile_flags); free(opt); set_failing_cmd(cmd, size); return; }
        extra = scoped_extra;
    }
    if (!opt) {
        free(compile_flags);
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        set_failing_cmd(cmd, size);
        return;
    }
    /* The program's C, or its units compiled here (#4174), as position
     * independent as the library or the executable they go into. */
    const char* unit_pic = (g_emit_lib && !g_emit_exe) ? "-fPIC -DAETHER_NO_LIB_MAIN "
                         : harden_pie[0] ? "-fPIE " : "";
    char* unit_flags = ae_strdup_printf("%s%s -pthread %s %s%s", unit_pic, compile_flags,
        tc.has_lib ? program_include_flags(cc, c_file, include_scan_extra, config_c,
                                           user_cflags, ae_includes)
                   : tc_include_flags(), ae_includes, macos_homebrew_flags(0));
    free(compile_flags);
    char* c_arg = unit_flags ? generated_c_link_arg(cc, unit_flags, c_file) : NULL;
    free(unit_flags);
    if (!c_arg) { free(opt); set_failing_cmd(cmd, size); return; }

    // Optional OpenSSL linker flags — baked in at `ae` build time from
    // pkg-config. When OpenSSL wasn't detected, this is an empty string
    // and HTTPS calls error cleanly at runtime.
#ifdef AETHER_OPENSSL_LIBS
    const char* openssl_libs = (required_libs & LINK_OPENSSL) ? AETHER_OPENSSL_LIBS : "";
#else
    const char* openssl_libs = "";
#endif

    // Same story for zlib — used by std.zlib.deflate/inflate. Empty
    // when zlib wasn't detected; std.zlib wrappers then report
    // "zlib unavailable" at runtime.
#ifdef AETHER_ZLIB_LIBS
    const char* zlib_libs = (required_libs & LINK_ZLIB) ? AETHER_ZLIB_LIBS : "";
#else
    const char* zlib_libs = "";
#endif

    // libnghttp2 — HTTP/2 server-side path (#260 Tier 2). Empty
    // when nghttp2 wasn't detected; http_server_set_h2 then
    // returns "HTTP/2 unavailable: built without libnghttp2".
#ifdef AETHER_NGHTTP2_LIBS
    const char* nghttp2_libs = (required_libs & LINK_NGHTTP2) ? AETHER_NGHTTP2_LIBS : "";
#else
    const char* nghttp2_libs = "";
#endif

    // libpcre2-8 — std.regex (Perl-compatible regex with captures,
    // $-substitutions, Unicode). Empty when not detected; std.regex
    // surfaces a clean "built without libpcre2-8" via last_error().
#ifdef AETHER_PCRE2_LIBS
    const char* pcre2_libs = (required_libs & LINK_PCRE2) ? AETHER_PCRE2_LIBS : "";
#else
    const char* pcre2_libs = "";
#endif
    // libbrotlienc and libbrotlidec power std.brotli. Empty when not detected,
    // and that emptiness is load-bearing: a box without the libraries must not
    // be handed a -lbrotlienc it cannot resolve.
#ifdef AETHER_BROTLI_LIBS
    const char* brotli_libs = (required_libs & LINK_BROTLI) ? AETHER_BROTLI_LIBS : "";
#else
    const char* brotli_libs = "";
#endif
#ifdef AETHER_ZSTD_LIBS
    /* libzstd powers std.zstd. Empty when not detected, and that emptiness is
     * load-bearing: a box without the library must not be handed a -lzstd it
     * cannot resolve. */
    const char* zstd_libs = (required_libs & LINK_ZSTD) ? AETHER_ZSTD_LIBS : "";
#else
    const char* zstd_libs = "";
#endif
    // Source-fallback (no libaether.a): compile the VENDORED pcre2 engine
    // (#1389) and libfyaml — see ae_vendored_src_defs for the rationale. The
    // defines activate aether_pcre2_vendored.c and aether_libfyaml_vendored.c
    // from the MANIFEST list; the -l flags are dropped because the symbols
    // come from the compiled sources.
    const char* vendored_src_defs = "";
    if (!tc.has_lib) {
        vendored_src_defs = ae_vendored_src_defs();
        pcre2_libs = "";
        // The runtime is compiled without AETHER_HAS_OPENSSL and the rest;
        // see fallback_lib_if_links.
        openssl_libs = fallback_lib_if_links(cc, "", openssl_libs, "openssl");
        zlib_libs = fallback_lib_if_links(cc, "", zlib_libs, "zlib");
        nghttp2_libs = fallback_lib_if_links(cc, "", nghttp2_libs, "nghttp2");
        brotli_libs = fallback_lib_if_links(cc, "", brotli_libs, "brotli");
        zstd_libs = fallback_lib_if_links(cc, "", zstd_libs, "zstd");
    }

    // libcasper + cap_* services — std.casper delegates DNS / passwd /
    // sysctl past Capsicum capability mode. FreeBSD-only; empty on
    // every other platform, where std.casper links its stub path.
#ifdef __FreeBSD__
    char casper_libs_buf[1024];
    freebsd_casper_libs(casper_libs_buf, sizeof(casper_libs_buf));
    const char* casper_libs = casper_libs_buf;
#else
    const char* casper_libs = "";
#endif

    // std.audio — vendored miniaudio backend (pthread/dl/m on Linux, audio
    // frameworks on macOS). Empty on platforms without them.
#ifdef AETHER_AUDIO_LIBS
    const char* audio_libs = AETHER_AUDIO_LIBS;
#else
    const char* audio_libs = "";
#endif
#ifdef AETHER_YAML_LIBS
    const char* yaml_libs = (required_libs & LINK_YAML) ? AETHER_YAML_LIBS : "";
#else
    const char* yaml_libs = "";
#endif
    /* The source fallback compiles the vendored libfyaml (above). */
    if (!tc.has_lib) yaml_libs = "";

    if (tc.has_lib) {
        char lib_dir[1024];
        strncpy(lib_dir, tc.lib, sizeof(lib_dir) - 1);
        lib_dir[sizeof(lib_dir) - 1] = '\0';
        char* slash = strrchr(lib_dir, '/');
        if (slash) *slash = '\0';

        /* -rdynamic on POSIX: adds the executable's static-linked
         * symbols (everything from libaether.a) to the dynamic
         * symbol table, so std.http.script_gateway and std.dl
         * can dlopen plugins that reference runtime symbols
         * (http_response_set_*, string_concat, etc.) without the
         * .so having to link against libaether itself. macOS gets
         * the same effect via -Wl,-export_dynamic which `-rdynamic`
         * maps to. Without this flag, a host built by `ae build`
         * would dlopen a script.so with RTLD_NOW and the resolver
         * would fail to find any libaether symbol — silently on
         * macOS via dynamic_lookup, hard-failing on Linux. */
        // Order matters: host-bridge .a files reference symbols in
        // libaether.a (aether_shared_map_*, etc.), so they must appear
        // BEFORE -laether on the link line — gcc resolves undefined
        // references left-to-right through static archives.
        // Emitted ONLY when the directory exists — macOS ld warns on a missing
        // -L and that warning corrupts exact-output test comparisons. See the
        // Windows branch above for the full rationale.
        char contrib_L[1100];
        char contrib_dir[1050];
        snprintf(contrib_dir, sizeof(contrib_dir), "%s/contrib", lib_dir);
        if (dir_exists(contrib_dir))
            snprintf(contrib_L, sizeof(contrib_L), "-L%s ", contrib_dir);
        else
            contrib_L[0] = '\0';
        const char* rt_arg = ae_runtime_link_arg();
        if (!rt_arg) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
        int w = snprintf(cmd, size,
            "%s %s %s %s %s%s %s -rdynamic -L%s %s%s %s -o \"%s\" -pthread -lm %s %s %s %s %s %s %s %s %s %s %s %s%s",
            cc, opt, program_include_flags(cc, c_file, include_scan_extra, config_c, user_cflags, ae_includes), ae_includes, c_arg, config_c, extra, lib_dir, contrib_L, g_host_bridge_link, rt_arg, out_file, openssl_libs, zlib_libs, nghttp2_libs, pcre2_libs, brotli_libs, zstd_libs, casper_libs, audio_libs, yaml_libs, ae_link, link_flags, binimport_link(),
            macos_homebrew_flags(!g_emit_obj && !g_emit_csrc));
        if (w >= (int)size) {
            cmd_too_long(cmd, size, w);
        }
    } else {
        if (!ae_runtime_srcs_ready()) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
        /* The runtime archive this compiler and these flags made before (#3813),
         * else (#2757) the runtime sources compiled to objects in parallel, when
         * that can be done; else the sources, compiled by this command. */
        char* rt_objs = NULL;
        if (!g_emit_obj && !g_emit_csrc) {
            /* The vendored defines first: their -I has to come ahead of
             * any other include directory (see ae_vendored_src_defs). No
             * module flags of the program, as on Windows (#4155). */
            if (g_shared_runtime) {
                /* #4159: the shared runtime built from these sources. */
                const char* sh = ae_build_src_shared_runtime(cc) ? ae_runtime_link_arg() : NULL;
                if (!sh || !(rt_objs = strdup(sh))) { free(opt); free(c_arg); set_failing_cmd(cmd, size); return; }
            } else {
                char* rt_cflags = ae_strdup_printf("%s %s %s %s", vendored_src_defs, opt,
                                                   tc_include_flags(), macos_homebrew_flags(0));
                if (rt_cflags) rt_objs = ae_cached_runtime(cc, rt_cflags);
                free(rt_cflags);
            }
        }
        // Order matters: host-bridge .a files reference runtime
        // symbols defined in tc.runtime_srcs (aether_shared_map_*,
        // etc.), so they appear BEFORE the runtime source list.
        int w = snprintf(cmd, size,
            "%s %s%s %s %s %s%s %s %s %s -rdynamic -o \"%s\" -pthread -lm %s %s %s %s %s %s %s %s %s %s %s %s%s",
            cc, vendored_src_defs, opt, tc_include_flags(), ae_includes, c_arg, config_c, extra, g_host_bridge_link, rt_objs ? rt_objs : tc.runtime_srcs, out_file, openssl_libs, zlib_libs, nghttp2_libs, pcre2_libs, brotli_libs, zstd_libs, casper_libs, audio_libs, yaml_libs, ae_link, link_flags, binimport_link(),
            macos_homebrew_flags(!g_emit_obj && !g_emit_csrc));
        free(rt_objs);
        if (w >= (int)size) {
            cmd_too_long(cmd, size, w);
        }
    }
#endif
    free(opt);
    free(c_arg);
    free(scoped_extra);
    free(scoped_srcs);
    free(src_include_dirs);
}

/* #3775: the command that checks `c_file` compiles, -fsyntax-only, with the C
 * compiler, the include paths and the cflags a build of it uses, then
 * `extra`. Nothing is written and nothing is linked, so it takes none of the
 * link arguments build_gcc_cmd adds (gcc warns of each unused input). */
void build_syntax_check_cmd(char* cmd, size_t size, const char* c_file, const char* extra) {
#ifdef _WIN32
    if (!ensure_gcc_windows()) {
        set_failing_cmd(cmd, size);
        return;
    }
    const char* cc = s_gcc_cmd;
#else
    const char* cc = posix_driven_cc();
    if (!cc) {
        fprintf(stderr, "Error: no C compiler found (looked for gcc, then cc).\n");
        set_failing_cmd(cmd, size);
        return;
    }
#endif
    const char* ae_includes = get_aether_include_flags(c_file);
    if (!ae_includes) {   /* out of memory, said */
        set_failing_cmd(cmd, size);
        return;
    }
    int w = snprintf(cmd, size, "%s -fsyntax-only%s%s %s %s %s %s \"%s\"%s", cc, AETHER_WRAP_CFLAGS,
                     bracket_depth_flags(cc), AETHER_REQUIRED_DEFINES, get_cflags(),
                     tc_include_flags(), ae_includes, c_file, extra ? extra : "");
    if (w >= (int)size) cmd_too_long(cmd, size, w);
}

/* #3812: the command that compiles `c_file` to the object `obj_file` for
 * --emit=obj: the C compiler and the compile flags the executable's compile
 * step uses (generated_c_compile_flags), the include paths, and none of the
 * link arguments. The compiler is the one a native build drives: on Windows
 * $AE_CC / $CC, then PATH, then the WinLibs download, checked as every
 * other build checks it; on POSIX $AE_CC / $CC (a command prefix, the
 * program and any flags, so not quoted whole, #2545), else gcc, else cc.
 * 0, said, when no command can be made. */
static int build_obj_compile_cmd(char* cmd, size_t size, const char* c_file,
                                 const char* obj_file, bool optimize) {
#ifdef _WIN32
    if (!ensure_gcc_windows()) return 0;
    const char* cc = s_gcc_cmd;
#else
    const char* cc = c_backend_env_override();
    if (!cc) cc = (system("command -v gcc >/dev/null 2>&1") == 0) ? "gcc" : "cc";
#endif
    const char* includes = get_aether_include_flags(c_file);   /* #1986 */
    if (!includes) return 0;   /* out of memory, said */
    char* flags = generated_c_compile_flags(cc, optimize, get_cflags());
    if (!flags) {
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        return 0;
    }
    int w = snprintf(cmd, size, "%s -c %s %s %s \"%s\" -o \"%s\"", cc, flags,
                     tc_include_flags(), includes, c_file, obj_file);
    free(flags);
    if (w >= (int)size) {
        /* The include list has no length limit (#2536); a cut command would
         * compile without the directories past the cut. */
        cmd_too_long(cmd, size, w);
        return 0;
    }
    return 1;
}

/* The runtime sources of a wasm build, as emcc arguments: each path
 * runtime/coop_runtime_sources.txt lists, under the source root (share/aether
 * on an installed tree), one per line of the file, comments (#) and blank
 * lines skipped. Malloc'd; NULL, said, when the file cannot be read. */
static char* wasm_runtime_sources(void) {
    char* list_path = ae_path_printf("%s/runtime/coop_runtime_sources.txt", tc.src_root);
    FILE* f = list_path ? fopen(list_path, "r") : NULL;
    if (!f) {
        fprintf(stderr, "Error: cannot read %s, the runtime list of a wasm build.\n",
                list_path ? list_path : "runtime/coop_runtime_sources.txt");
        free(list_path);
        return NULL;
    }
    size_t cap = 4096, len = 0;
    char* out = malloc(cap);
    char line[1024];
    while (out && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' ||
                         line[n - 1] == '\t'))
            line[--n] = '\0';
        if (n == 0 || line[0] == '#') continue;
        size_t need = len + strlen(tc.src_root) + 1 + n + 2;
        if (need > cap) {
            while (cap < need) cap *= 2;
            char* grown = realloc(out, cap);
            if (!grown) { free(out); out = NULL; break; }
            out = grown;
        }
        len += (size_t)snprintf(out + len, cap - len, "%s/%s ", tc.src_root, line);
    }
    fclose(f);
    if (!out) fprintf(stderr, "Error: out of memory reading %s.\n", list_path);
    else if (len == 0) {
        fprintf(stderr, "Error: %s lists no runtime sources.\n", list_path);
        free(out);
        out = NULL;
    }
    free(list_path);
    return out;
}

static int build_wasm_cmd(char* cmd, size_t size,
                          const char* c_file, const char* out_file) {
    // Build include paths from toolchain root
    char includes[8192];
    if (tc_include_flags()[0]) {
        strncpy(includes, tc_include_flags(), sizeof(includes) - 1);
        includes[sizeof(includes) - 1] = '\0';
    } else {
        static const char* include_dirs[] = {
            "include",   /* libaether.h, which runtime/libaether_caps.c and aether_exec.c include */
            "runtime", "runtime/actors", "runtime/scheduler",
            "runtime/utils", "runtime/memory", "runtime/config",
            "std", "std/string", "std/io", "std/math",
            "std/net", "std/collections", "std/json", NULL
        };
        includes[0] = '\0';
        for (int i = 0; include_dirs[i]; i++) {
            char flag[2048];
            /* src_root, not root: installed trees keep these under
             * share/aether/ (see the src_root derivation). */
            snprintf(flag, sizeof(flag), "-I%s/%s ", tc.src_root, include_dirs[i]);
            strncat(includes, flag, sizeof(includes) - strlen(includes) - 1);
        }
    }

    /* #1986: the -I for a module that declared a `@c_include`; the wasm
     * target compiles the same generated C, so it needs the same paths. */
    {
        const char* extra_inc = get_aether_include_flags(c_file);
        if (!extra_inc) return 0;   /* out of memory, said */
        if (extra_inc[0]) {
            /* Refused rather than cut: a cut -I loses the directories after
             * it, and the error would be a header the compiler cannot find. */
            if (strlen(includes) + 1 + strlen(extra_inc) >= sizeof(includes)) {
                fprintf(stderr, "Error: the @c_include directories do not fit the "
                                "%zu-byte include path of a wasm build.\n", sizeof(includes));
                return 0;
            }
            strcat(includes, " ");
            strcat(includes, extra_inc);
        }
    }

    /* The runtime it links: runtime/coop_runtime_sources.txt, the one list the
     * ci-wasm and ESP32 builds read too, installed with the runtime (#3383).
     * ae kept a copy of its own, which drifted: it lacked
     * aether_resource_caps.c, which every string release calls, so no program
     * linked. */
    char* runtime = wasm_runtime_sources();
    if (!runtime) return 0;   /* said */

    /* --emit=lib: a side-effect-free module with named exports rather than a
     * program. Emscripten spells that -sEXPORTED_FUNCTIONS (leading underscore
     * per its C ABI convention) with --no-entry, where the zig backend spells
     * it -Wl,--export= with -Wl,--no-entry. The SET is derived by the same
     * helper for both, so the two backends cannot drift.
     *
     * -sEXPORTED_RUNTIME_METHODS=ccall,cwrap and MODULARIZE give the JS half
     * a callable surface; without them a consumer gets a module whose exports
     * exist in the wasm but have no wrapper to reach them. Sized to fit:
     * a 16 KB buffer dropped the exports past it (#2537). */
    char* lib_flags = NULL;
    if (g_emit_lib && !g_emit_exe) {
        int n;
        char* names = wasm_collect_export_names(c_file, g_wasm_exports, &n);
        if (!names) { free(runtime); return 0; }   /* out of memory, said */
        static const char base[] = "--no-entry -sEXPORTED_RUNTIME_METHODS=ccall,cwrap "
                                   "-sALLOW_MEMORY_GROWTH=1 -sEXPORTED_FUNCTIONS=_malloc,_free";
        size_t cap = sizeof(base) + strlen(names) + (size_t)n;
        lib_flags = malloc(cap);
        if (!lib_flags) {
            free(names);
            fprintf(stderr, "Error: out of memory listing the wasm exports.\n");
            free(runtime);
            return 0;
        }
        size_t p = (size_t)snprintf(lib_flags, cap, "%s", base);
        for (char* line = strtok(names, "\n"); line; line = strtok(NULL, "\n"))
            p += (size_t)snprintf(lib_flags + p, cap - p, ",_%s", line);
        free(names);
    }

    /* AETHER_WRAP_CFLAGS: emcc is clang, and the wasm build compiles the same
     * generated C as every other target, so it owes the same `int` semantics
     * (#1957). AETHER_CLANG_DEPTH_CFLAGS for the same reason: Clang refuses C
     * nested past 256 brackets unless told otherwise (#3574). */
    int w = snprintf(cmd, size,
        "emcc -O2" AETHER_WRAP_CFLAGS AETHER_CLANG_DEPTH_CFLAGS
        " -DAETHER_NO_THREADING -DAETHER_NO_FILESYSTEM -DAETHER_NO_NETWORKING "
        "%s %s \"%s\" %s -o \"%s\" -lm "
        "-Wall -Wextra -Wno-unused-parameter -Wno-unused-function "
        "-Wno-unused-variable -Wno-missing-field-initializers -Wno-unused-label",
        lib_flags ? lib_flags : "", includes, c_file, runtime, out_file);
    free(lib_flags);
    free(runtime);
    if (w >= (int)size) {
        cmd_too_long(cmd, size, w);
        return 0;
    }

    return 1;
}

// --------------------------------------------------------------------------
// Binary-import prepass: consume a precompiled `--emit=lib` artifact as
// an Aether `import`. When a program does `import foo` and there is no
// `foo` source module but a `libfoo.so` / `foo.so` is on the search
// path, we read that artifact's `aether_lib_meta()` catalog (the v2
// schema, including closure-context records) and synthesize a small
// Aether interface stub — `@extern(...)` declarations for the function
// exports and trailing-block `builder` wrappers for the builder DSL
// entry points. The stub is dropped into a temp dir that is prepended
// to the module search path, so the existing source-import machinery
// (typecheck, namespace prefixing, builder registration) rehydrates the
// library with full call-site fidelity — `foo.greet(x)` and
// `foo.route(p) { ... }` read exactly as if compiled in the same cycle.
// The artifact itself is added to the link line. Windows too since #2297:
// the DLL is mapped without running its init code (ae_lib_open).
// --------------------------------------------------------------------------

/* ---- Reading an artifact's catalog (POSIX and, since #2297, Windows) ----
 *
 * `ae` maps a library only to read its aether_lib_meta() catalog. On
 * Windows the DLL is mapped with DONT_RESOLVE_DLL_REFERENCES: its DllMain
 * and TLS callbacks do not run and its imports are not loaded (aether.dll
 * need not be findable at build time). aether_lib_meta() only returns the
 * address of relocated static data, which that mapping provides. */
#ifdef _WIN32
static void* ae_lib_map(const char* path) {
    return (void*)LoadLibraryExA(path, NULL, DONT_RESOLVE_DLL_REFERENCES);
}
static void* ae_lib_sym(void* h, const char* name) {
    return (void*)GetProcAddress((HMODULE)h, name);
}
static void ae_lib_close(void* h) { FreeLibrary((HMODULE)h); }
static void ae_lib_why(const char* path) {
    fprintf(stderr, "note: %s is there to import, but could not be loaded (LoadLibrary error %lu)\n",
            path, (unsigned long)GetLastError());
}
#else
static void* ae_lib_map(const char* path) { return dlopen(path, RTLD_LAZY | RTLD_LOCAL); }
static void* ae_lib_sym(void* h, const char* name) { return dlsym(h, name); }
static void ae_lib_close(void* h) { dlclose(h); }
static void ae_lib_why(const char* path) {
    const char* e = dlerror();
    fprintf(stderr, "note: %s is there to import, but could not be loaded: %s\n", path, e ? e : "(no reason given)");
}
#endif

/* The loader takes a name with no directory for one to look up in its own
 * search path, so `ae lib-info libx.so` did not find the file next to it.
 * One that is a file here is that file. */
static void* ae_lib_open(const char* path) {
    if (strpbrk(path, "/\\") || !path_exists(path)) return ae_lib_map(path);
    char* here = ae_path_printf("./%s", path);
    void* h = ae_lib_map(here);
    free(here);
    return h;
}

/* The cross target this build is for (zig's spelling), or NULL. */
static const char* ae_import_target(void) {
    return g_build_target ? cross_target_to_zig(g_build_target) : NULL;
}

typedef const _AeLibInfoMeta* (*ae_meta_fn_t)(void);

/* A library's catalog, opened to read: through the loaded library, or from
 * the plain copy in its file (emit_lib_plain_catalog in codegen.c), which a
 * library for another machine can be read by. */
typedef struct {
    void* lib;            /* loaded, or NULL */
    char* file;           /* the file's bytes, which the strings point into */
    void** blocks;        /* the tables made for it */
    int block_count;
    const char* p;        /* the next field, and the end of the bytes */
    const char* end;
    int bad;              /* a field missing or not the number it must be */
} AeCatalog;

static const char* ae_cat_str(AeCatalog* c) {
    const char* s = c->p;
    const char* e = c->bad || s >= c->end ? NULL : memchr(s, '\0', (size_t)(c->end - s));
    if (!e) { c->bad = 1; return ""; }
    c->p = e + 1;
    return s[0] == '\001' && !s[1] ? NULL : s;
}

static int ae_cat_int(AeCatalog* c) {
    const char* s = ae_cat_str(c);
    char* e = NULL;
    long v = s && s[0] ? strtol(s, &e, 10) : -1;
    if (!e || *e || v < 0 || v > INT_MAX) { c->bad = 1; return 0; }
    return (int)v;
}

/* A count of records; each takes at least a byte, so one past the rest of
 * the file is refused before a table is made for it. */
static int ae_cat_count(AeCatalog* c) {
    int n = ae_cat_int(c);
    if (!c->bad && n > c->end - c->p) c->bad = 1;
    return c->bad ? 0 : n;
}

static void* ae_cat_table(AeCatalog* c, int n, size_t each) {
    void* t = calloc((size_t)n + 1, each);
    void** grown = realloc(c->blocks, sizeof(void*) * (size_t)(c->block_count + 1));
    if (!t || !grown) { fprintf(stderr, "Error: out of memory.\n"); exit(1); }
    c->blocks = grown;
    c->blocks[c->block_count++] = t;
    return t;
}

static const char* const* ae_cat_strings(AeCatalog* c, int n) {
    const char** t = ae_cat_table(c, n, sizeof(char*));
    for (int i = 0; i < n && !c->bad; i++) t[i] = ae_cat_str(c);
    return t;
}

/* The catalog whose fields follow the marker, in emit_lib_plain_catalog's
 * order. NULL when they are not one. */
static const _AeLibInfoMeta* ae_cat_fields(AeCatalog* c, int elf) {
    _AeLibInfoMeta* m = ae_cat_table(c, 1, sizeof(*m));
    m->schema_version = ae_cat_str(c);
    m->aether_version = ae_cat_str(c);
    m->primary_source = ae_cat_str(c);
    m->function_count = ae_cat_count(c);
    _AeLibInfoFn* fns = ae_cat_table(c, m->function_count, sizeof(*fns));
    for (int i = 0; i < m->function_count && !c->bad; i++) {
        fns[i].aether_name = ae_cat_str(c);
        fns[i].c_symbol = ae_cat_str(c);
        fns[i].signature = ae_cat_str(c);
        fns[i].source_file = ae_cat_str(c);
        fns[i].source_line = ae_cat_int(c);
    }
    m->functions = fns;
    m->closure_count = ae_cat_count(c);
    _AeLibInfoClosure* clos = ae_cat_table(c, m->closure_count, sizeof(*clos));
    for (int i = 0; i < m->closure_count && !c->bad; i++) {
        clos[i].name = ae_cat_str(c);
        clos[i].role = ae_cat_str(c);
        clos[i].enclosing_export = ae_cat_str(c);
        clos[i].signature = ae_cat_str(c);
        clos[i].capture_count = ae_cat_count(c);
        _AeLibInfoCap* caps = ae_cat_table(c, clos[i].capture_count, sizeof(*caps));
        for (int k = 0; k < clos[i].capture_count && !c->bad; k++) {
            caps[k].name = ae_cat_str(c);
            caps[k].type = ae_cat_str(c);
        }
        clos[i].captures = caps;
        clos[i].source_file = ae_cat_str(c);
        clos[i].source_line = ae_cat_int(c);
    }
    m->closures = clos;
    m->constant_count = ae_cat_count(c);
    _AeLibInfoConst* consts = ae_cat_table(c, m->constant_count, sizeof(*consts));
    for (int i = 0; i < m->constant_count && !c->bad; i++) {
        consts[i].name = ae_cat_str(c);
        consts[i].type = ae_cat_str(c);
        consts[i].value = ae_cat_str(c);
    }
    m->constants = consts;
    m->struct_count = ae_cat_count(c);
    _AeLibInfoStruct* structs = ae_cat_table(c, m->struct_count, sizeof(*structs));
    for (int i = 0; i < m->struct_count && !c->bad; i++) {
        structs[i].name = ae_cat_str(c);
        structs[i].kind = ae_cat_str(c);
        structs[i].field_count = ae_cat_count(c);
        _AeLibInfoField* fields = ae_cat_table(c, structs[i].field_count, sizeof(*fields));
        for (int k = 0; k < structs[i].field_count && !c->bad; k++) {
            fields[k].name = ae_cat_str(c);
            fields[k].type = ae_cat_str(c);
            fields[k].flags = ae_cat_str(c);
        }
        structs[i].fields = fields;
        structs[i].source_file = ae_cat_str(c);
        structs[i].source_line = ae_cat_int(c);
    }
    m->structs = structs;
    if (ae_cat_int(c)) m->source_signatures = ae_cat_strings(c, m->function_count);
    if (ae_cat_int(c)) {   /* a package library: each record's module */
        m->function_modules = ae_cat_strings(c, m->function_count);
        m->constant_modules = ae_cat_strings(c, m->constant_count);
        m->closure_modules = ae_cat_strings(c, m->closure_count);
    }
    m->runtime = ae_cat_str(c);
    m->actors = ae_cat_int(c);
    if (ae_cat_int(c)) {
        unsigned char* unused = ae_cat_table(c, m->closure_count, 1);
        for (int i = 0; i < m->closure_count && !c->bad; i++) unused[i] = ae_cat_int(c) != 0;
        m->closure_config_unused = unused;
    }
    m->string_release = ae_cat_str(c);
    m->outcome = ae_cat_str(c);
    m->host_abi = ae_cat_int(c);
    m->runtime_abi = ae_cat_str(c);
    m->requires = ae_cat_str(c);
    if (ae_cat_int(c) && elf && m->requires) {   /* a duty of an ELF library's importer */
        size_t n = strlen(m->requires) + sizeof(",own_runtime");
        char* r = ae_cat_table(c, (int)n, 1);
        snprintf(r, n, "%s,own_runtime", m->requires);
        m->requires = r;
    }
    if (ae_cat_int(c)) {
        const char** mods = ae_cat_table(c, m->struct_count, sizeof(char*));
        const char** names = ae_cat_table(c, m->struct_count, sizeof(char*));
        for (int i = 0; i < m->struct_count && !c->bad; i++) {
            mods[i] = ae_cat_str(c);
            names[i] = ae_cat_str(c);
        }
        m->struct_modules = mods;
        m->struct_names = names;
    }
    if (ae_cat_int(c)) m->closure_factories = ae_cat_strings(c, m->closure_count);
    m->distinct_count = ae_cat_count(c);
    const char** dt[3];
    for (int k = 0; k < 3; k++) dt[k] = ae_cat_table(c, m->distinct_count, sizeof(char*));
    for (int i = 0; i < m->distinct_count && !c->bad; i++)
        for (int k = 0; k < 3; k++) dt[k][i] = ae_cat_str(c);
    m->distinct_names = dt[0];
    m->distinct_bases = dt[1];
    m->distinct_modules = dt[2];
    m->embedded_count = ae_cat_count(c);
    m->embedded_modules = ae_cat_strings(c, m->embedded_count);
    if (ae_cat_int(c)) m->quote_trees = ae_cat_strings(c, m->function_count);
    m->enum_count = ae_cat_count(c);
    const char** en[4];
    for (int k = 0; k < 4; k++) en[k] = ae_cat_table(c, m->enum_count, sizeof(char*));
    for (int i = 0; i < m->enum_count && !c->bad; i++)
        for (int k = 0; k < 4; k++) en[k][i] = ae_cat_str(c);
    m->enum_names = en[0];
    m->enum_modules = en[1];
    m->enum_source_names = en[2];
    m->enum_members = en[3];
    const char* last = ae_cat_str(c);
    return !c->bad && last && strcmp(last, "END") == 0 ? m : NULL;
}

static void ae_catalog_close(AeCatalog* c) {
    if (c->lib) ae_lib_close(c->lib);
    for (int i = 0; i < c->block_count; i++) free(c->blocks[i]);
    free(c->blocks);
    free(c->file);
    memset(c, 0, sizeof(*c));
}

/* The catalog in the file at `path`, without loading it; NULL when it has
 * none (a library older than the plain copy). */
static const _AeLibInfoMeta* ae_catalog_read(const char* path, AeCatalog* c) {
    static const char mark[] = "AETHER-LIB-CATALOG\0" "1";   /* and its NUL */
    memset(c, 0, sizeof(*c));
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (size > 0 && fseek(f, 0, SEEK_SET) == 0) c->file = malloc((size_t)size);
    size_t got = c->file ? fread(c->file, 1, (size_t)size, f) : 0;
    fclose(f);
    int elf = got > 4 && memcmp(c->file, "\x7f" "ELF", 4) == 0;
    c->end = c->file + got;
    for (const char* at = c->file; at && (size_t)(c->end - at) >= sizeof(mark); at++) {
        at = memchr(at, mark[0], (size_t)(c->end - at) - sizeof(mark) + 1);
        if (!at) break;
        if (memcmp(at, mark, sizeof(mark)) != 0) continue;
        c->p = at + sizeof(mark);
        c->bad = 0;
        const _AeLibInfoMeta* m = ae_cat_fields(c, elf);
        if (m) return m;
    }
    ae_catalog_close(c);
    return NULL;
}

/* The catalog of the library at `path`; NULL when it cannot be had. For a
 * cross build it is read from the file, and a library without the plain copy
 * is loaded, which one this machine can run allows. Otherwise it is asked of
 * the loaded library, `why` saying what kept it from loading. */
static const _AeLibInfoMeta* ae_catalog_open(const char* path, AeCatalog* c, int why) {
    memset(c, 0, sizeof(*c));
    if (ae_import_target()) {
        const _AeLibInfoMeta* m = ae_catalog_read(path, c);
        if (m) return m;
    }
    c->lib = ae_lib_open(path);
    if (!c->lib) {
        if (why) ae_lib_why(path);
        return NULL;
    }
    ae_meta_fn_t mf = (ae_meta_fn_t)ae_lib_sym(c->lib, "aether_lib_meta");
    const _AeLibInfoMeta* m = mf ? mf() : NULL;
    if (!m) ae_catalog_close(c);
    return m;
}

/* The directories of the binary libraries this build links, for staging
 * the DLLs next to a Windows output and for `ae run`'s PATH. ';'-joined,
 * grown as needed; NULL when there are none. */
static char* g_binimport_dirs = NULL;
/* Imported libraries, by runtime: a program that imports a library linked
 * against the shared runtime has to link it too (#2297). */
static int g_binimport_shared_rt = 0;
static int g_binimport_static_rt = 0;
static char g_binimport_static_names[1024] = "";
/* Those of them that run actors (catalog >= 1.7). */
static char g_binimport_static_actor_names[1024] = "";
/* An import, and not --shared-runtime, chose the shared runtime. */
static bool g_binimport_chose_shared = false;
/* A library this build imports was refused, and said why: the build stops
 * there, and under `ae test` that test alone does (#4261). */
static bool g_binimport_refused = false;

// The argument list ("a, b") that forwards a parameter list ("a: A, b: B").
/* `params` (`name: T, ...`, `len` bytes of it) with each name written as a
 * raw identifier, `` `state`: ptr ``: a catalog records a parameter's name
 * as the source spelled it inside the backticks, and a name that is a
 * keyword (Ae3D's `state`) did not parse in the stub. A raw identifier is
 * any name, so every one is escaped. */
static void ae_escape_param_names(const char* params, int len, char* out, size_t cap) {
    size_t off = 0;
    int depth = 0, at_name = 1;
    out[0] = '\0';
    for (int i = 0; i < len && off + 4 < cap; i++) {
        char c = params[i];
        if (c == '"') {   /* a string default, copied as it is */
            int j = i + 1;
            while (j < len && params[j] != '"') { if (params[j] == '\\' && j + 1 < len) j++; j++; }
            if (j < len) j++;
            int n = snprintf(out + off, cap - off, "%.*s", j - i, params + i);
            if (n > 0 && (size_t)n < cap - off) off += (size_t)n;
            i = j - 1;
            at_name = 0;
            continue;
        }
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        if (at_name && depth == 0 && (isalpha((unsigned char)c) || c == '_')) {
            int j = i;
            while (j < len && (isalnum((unsigned char)params[j]) || params[j] == '_')) j++;
            int k = j;
            while (k < len && params[k] == ' ') k++;
            if (k < len && params[k] == ':') {
                int n = snprintf(out + off, cap - off, "`%.*s`", j - i, params + i);
                if (n > 0 && (size_t)n < cap - off) off += (size_t)n;
                i = j - 1;
                at_name = 0;
                continue;
            }
        }
        if (c == ',' && depth == 0) at_name = 1;
        else if (c != ' ' && c != '`') at_name = 0;
        out[off++] = c;
        out[off] = '\0';
    }
}

/* `params` without its defaults (`b: float = 1.5` -> `b: float`): an
 * @extern takes none, so a stub whose export has defaults declares the
 * extern without them and a wrapper with them. */
static void ae_strip_param_defaults(const char* params, char* out, size_t cap) {
    size_t off = 0;
    int depth = 0, skipping = 0;
    out[0] = '\0';
    for (const char* p = params; *p && off + 1 < cap; p++) {
        if (*p == '"') {
            const char* q = p + 1;
            while (*q && *q != '"') { if (*q == '\\' && q[1]) q++; q++; }
            if (!skipping) {
                size_t n = (size_t)(q - p) + (*q ? 1 : 0);
                if (off + n + 1 > cap) n = cap - off - 1;
                memcpy(out + off, p, n);
                off += n;
            }
            p = *q ? q : q - 1;
            continue;
        }
        if (*p == '(' || *p == '[') depth++;
        else if (*p == ')' || *p == ']') depth--;
        if (depth == 0 && *p == '=') {
            while (off > 0 && out[off - 1] == ' ') off--;
            skipping = 1;
            continue;
        }
        if (depth == 0 && *p == ',') skipping = 0;
        if (!skipping) out[off++] = *p;
    }
    out[off] = '\0';
}

static int ae_params_have_defaults(const char* params) {
    size_t cap = strlen(params) + 1;
    char* stripped = malloc(cap);
    if (!stripped) return 0;
    ae_strip_param_defaults(params, stripped, cap);
    int differs = strcmp(stripped, params) != 0;
    free(stripped);
    return differs;
}

/* #4100: `params` with each slice parameter (`xs: int[]`) declared
 * `@aether`, so the extern a stub declares passes the slice itself, as the
 * library's export takes it, and not C's bare element pointer. On the
 * heap; the caller frees it. */
static char* ae_extern_slices(const char* params) {
    size_t n = strlen(params), cap = n * 2 + 16, off = 0;
    char* out = malloc(cap);
    if (!out) return NULL;
    int depth = 0;
    const char* p = params;
    while (*p) {
        if (*p == '"') {   /* a string default, as it is */
            const char* q = p + 1;
            while (*q && *q != '"') { if (*q == '\\' && q[1]) q++; q++; }
            if (*q) q++;
            memcpy(out + off, p, (size_t)(q - p));
            off += (size_t)(q - p);
            p = q;
            continue;
        }
        if (*p == '(' || *p == '[') depth++;
        else if (*p == ')' || *p == ']') depth--;
        out[off++] = *p;
        if (*p == ':' && depth == 0) {
            /* The type runs to the next top-level `,` or `=`. */
            const char* t = p + 1;
            int d = 0;
            const char* e = t;
            while (*e && !(d == 0 && (*e == ',' || *e == '='))) {
                if (*e == '(' || *e == '[') d++;
                else if (*e == ')' || *e == ']') d--;
                e++;
            }
            const char* last = e;
            while (last > t && last[-1] == ' ') last--;
            int marked = 0;   /* `@aether` already, within this type only */
            for (const char* q = t; q + 7 <= last && !marked; q++)
                marked = strncmp(q, "@aether", 7) == 0;
            if (last - t >= 2 && last[-1] == ']' && last[-2] == '[' && !marked) {
                memcpy(out + off, " @aether", 8);
                off += 8;
            }
        }
        p++;
    }
    out[off] = '\0';
    return out;
}

static void ae_param_names(const char* params, char* args, size_t acap) {
    size_t off = 0;
    int depth = 0, first = 1;
    const char* start = params;
    args[0] = '\0';
    for (const char* p = params; ; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') depth--;
        if ((*p == ',' && depth == 0) || *p == '\0') {
            while (*start == ' ') start++;
            const char* colon = strchr(start, ':');
            if (colon && colon < p && colon > start) {
                int n = snprintf(args + off, acap - off, "%s%.*s", first ? "" : ", ",
                                 (int)(colon - start), start);
                if (n > 0 && (size_t)n < acap - off) off += (size_t)n;
                first = 0;
            }
            if (*p == '\0') break;
            start = p + 1;
        }
    }
}

/* #2931: the declaration of an export whose result is a string, which the
 * library hands its caller one reference to. On the shared runtime the
 * declaration takes it as it is (`@heap`). A library with a runtime of its
 * own made it in that runtime, which alone may free it: the stub copies it
 * into the program's (aether_string_import) and gives the library's back
 * through the release its catalog names. `kind` is "" or "builder ", and
 * `with` a builder's " with <factory>" (schema >= 1.13), else "". */
/* #2956: set while a stub is written for a library whose catalog names its
 * outcome accessor (schema >= 1.10): each call is followed by __aeo_check(),
 * which raises a failed call again as a panic in the program. */
static int s_aeo_check = 0;

static void ae_emit_string_export(FILE* out, const char* kind, const char* with,
                                  const char* csym,
                                  const char* ext_name, const char* name,
                                  const char* ext_params, const char* params,
                                  const char* call_args, int shared) {
    const char* check = s_aeo_check ? "    __aeo_check()\n" : "";
    const char* tail = kind[0] ? with : " -> string";
    if (shared) {
        /* The call needs a wrapper to be checked: the extern takes another name. */
        char ext_own[300];
        if (s_aeo_check && !strcmp(ext_name, name)) {
            snprintf(ext_own, sizeof(ext_own), "__aex_%s", name);
            ext_name = ext_own;
        }
        fprintf(out, "@extern(\"%s\") %s(%s) -> string @heap\n", csym, ext_name, ext_params);
        if (!strcmp(ext_name, name)) return;
        fprintf(out, "%s%s(%s)%s {\n    _aes_s = %s(%s)\n%s    return _aes_s\n}\n", kind, name,
                params, tail, ext_name, call_args, check);
        return;
    }
    /* #3388: a failed call's string goes back to the library before the
     * failure is raised here, which skips the rest. A library built since
     * returns none (NULL, which the release takes); one built before
     * returned its result whatever the outcome. */
    fprintf(out, "@extern(\"%s\") __aes_%s(%s) -> ptr\n", csym, name, ext_params);
    fprintf(out, "%s%s(%s)%s {\n", kind, name, params, tail);
    fprintf(out, "    _aes_h = __aes_%s(%s)\n", name, call_args);
    if (s_aeo_check) fprintf(out, "    if __aeo_code() != 0 {\n        __aes_release(_aes_h)\n    }\n");
    fprintf(out, "%s", check);
    fprintf(out, "    _aes_s = __aes_import(_aes_h)\n");
    fprintf(out, "    __aes_release(_aes_h)\n");
    fprintf(out, "    return _aes_s\n}\n");
}

/* #2956: a function export, its call followed by the outcome check. */
/* #3547: the attribute an export's result takes in the stub. A closure an
 * export returns is the reference the export's return hands over (R3), not
 * a C function's lent one (R4): `@heap` says the caller owns it, so the
 * program gives it back. Without it the program took the closure as lent,
 * retained it once more, and the library's reference was never released. A
 * bare `fn`, or a closure type with a parameter's mode (`fn(@keep ptr)`), is
 * a closure; `fn(T) -> R` is a typed C function pointer, which owns
 * nothing. */
static const char* ae_result_attr(const char* ret) {
    if (!ret) return "";
    if (strcmp(ret, "fn") == 0) return " @heap";
    if (strncmp(ret, "fn(", 3) == 0) return strchr(ret, '@') ? " @heap" : "";
    /* #4158: a slice result is the AetherSlice the export returns, its
     * length with it, not C's bare element pointer. #4258: and a fixed
     * array, alone or in a tuple, is in the struct the export returns.
     * `bit_set[E]` ends in a bracket and is a plain word. */
    if (ret[0] == '(') return strchr(ret, '[') ? " @aether" : "";
    size_t n = strlen(ret);
    if (n > 2 && ret[n - 1] == ']' && strncmp(ret, "bit_set[", 8) != 0) return " @aether";
    return "";
}

/* A tuple result's strings are the library's, handed over (#4100), so each
 * is declared `string @heap`: as a plain extern's they were borrowed, the
 * program retained them once more, and the library's reference leaked.
 * Returns the rewritten type (caller frees), or NULL for no change. */
static char* ae_heap_tuple(const char* ret) {
    if (!ret || ret[0] != '(') return NULL;
    size_t n = strlen(ret);
    char* out = malloc(n * 2 + 16);
    if (!out) return NULL;
    size_t o = 0;
    int depth = 0, changed = 0;
    const char* elem = ret + 1;
    for (const char* p = ret; *p; p++) {
        if (*p == '(' || *p == '[') depth++;
        if (*p == ')' || *p == ']') depth--;
        if (depth == 0 || (depth == 1 && *p == ',')) {
            /* End of a top-level element: `elem` up to p, trimmed. */
            const char* a = elem;
            const char* b = p;
            while (a < b && *a == ' ') a++;
            while (b > a && b[-1] == ' ') b--;
            if (b - a == 6 && strncmp(a, "string", 6) == 0) {
                memcpy(out + o, " @heap", 6);
                o += 6;
                changed = 1;
            }
            elem = p + 1;
        }
        out[o++] = *p;
        if (depth == 0) {
            memcpy(out + o, p + 1, strlen(p + 1));
            o += strlen(p + 1);
            break;
        }
    }
    out[o] = 0;
    if (!changed) { free(out); return NULL; }
    return out;
}

/* `check`: the outcome is read after the call (#2956). 0 for a wrapper that
 * is there only because the export has defaults, which an @extern cannot
 * declare. */
static void ae_emit_wrapped_export(FILE* out, const char* csym, const char* name,
                                   const char* params, const char* ret, int check) {
    /* #4107: both are no longer than `params`; a fixed size cut the
     * argument list of a long signature short, mid-name. */
    size_t cap = strlen(params) + 1;
    char* args = malloc(cap);
    char* ext_params = malloc(cap);
    if (!args || !ext_params) { free(args); free(ext_params); return; }
    ae_param_names(params, args, cap);
    ae_strip_param_defaults(params, ext_params, cap);
    char* ext_sl = ae_extern_slices(ext_params);
    if (ext_sl) { free(ext_params); ext_params = ext_sl; }
    int is_void = strcmp(ret, "void") == 0;
    const char* after = check ? "    __aeo_check()\n" : "";
    if (is_void) {
        fprintf(out, "@extern(\"%s\") __aex_%s(%s)\n", csym, name, ext_params);
        fprintf(out, "%s(%s) {\n    __aex_%s(%s)\n%s}\n", name, params, name, args, after);
    } else {
        char* hret = ae_heap_tuple(ret);
        fprintf(out, "@extern(\"%s\") __aex_%s(%s) -> %s%s\n", csym, name, ext_params,
                hret ? hret : ret, ae_result_attr(ret));
        free(hret);
        fprintf(out, "%s(%s) -> %s {\n    _aex_r = __aex_%s(%s)\n%s    return _aex_r\n}\n",
                name, params, ret, name, args, after);
    }
    free(args);
    free(ext_params);
}

static void ae_emit_checked_export(FILE* out, const char* csym, const char* name,
                                   const char* params, const char* ret) {
    ae_emit_wrapped_export(out, csym, name, params, ret, 1);
}

// Split a rendered signature "(A, B) -> R" into an Aether parameter list
// ("p0: A, p1: B"), a bare argument list ("p0, p1"), and the return type
// ("R", or "void"). Top-level comma split tracking paren depth; the ABI
// and builder signatures we see here are flat (no nested closure types).
static void ae_split_signature(const char* sig,
                               char* params, size_t pcap,
                               char* args, size_t acap,
                               char* ret, size_t rcap) {
    params[0] = '\0'; args[0] = '\0';
    snprintf(ret, rcap, "void");
    if (!sig) return;
    const char* lp = strchr(sig, '(');
    const char* arrow = strstr(sig, "->");
    if (arrow) {
        const char* r = arrow + 2;
        while (*r == ' ') r++;
        snprintf(ret, rcap, "%s", r);
        size_t rl = strlen(ret);
        while (rl > 0 && (ret[rl-1] == ' ' || ret[rl-1] == '\n')) ret[--rl] = '\0';
    }
    if (!lp) return;
    const char* rp = NULL;
    int depth = 0;
    for (const char* p = lp; *p; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') { if (--depth == 0) { rp = p; break; } }
    }
    if (!rp || rp <= lp + 1) return;  // "()" — no params

    /* #4107: the types are read where they are, between the parentheses;
     * copies of fixed size cut a long signature short. The caller sizes
     * params and args by ae_split_signature_cap. */
    size_t poff = 0, aoff = 0;
    int idx = 0, d = 0;
    const char* start = lp + 1;
    for (const char* p = lp + 1; ; p++) {
        if (p < rp) {
            if (*p == '(') d++;
            else if (*p == ')') d--;
        }
        if (p == rp || (*p == ',' && d == 0)) {
            size_t tn = (size_t)(p - start);
            while (tn > 0 && *start == ' ') { start++; tn--; }
            while (tn > 0 && start[tn-1] == ' ') tn--;
            if (tn > 0) {
                int n = snprintf(params + poff, poff < pcap ? pcap - poff : 0,
                                 "%sp%d: %.*s", idx ? ", " : "", idx, (int)tn, start);
                if (n > 0) poff += (size_t)n;
                n = snprintf(args + aoff, aoff < acap ? acap - aoff : 0,
                             "%sp%d", idx ? ", " : "", idx);
                if (n > 0) aoff += (size_t)n;
                idx++;
            }
            if (p == rp) break;
            start = p + 1;
        }
    }
}

/* What params and args of ae_split_signature need for `sig`: each type
 * gains a name (`p<i>: `) and a separator, and a type with its separator is
 * at least two bytes, so four times the signature holds either. */
static size_t ae_split_signature_cap(const char* sig) {
    return (sig ? strlen(sig) : 0) * 4 + 64;
}


/* Schema 1.12: a package library names each struct of its modules by the
 * module's path (ae3d_core__Model) and records the module and source name
 * of each. The stub of one module declares that module's structs under
 * their source names, and spells another module's as `<alias>.<Name>`
 * through an import of that module's stub (ae_binimport_qualify), and a
 * function a call default names in the same way (1.17). Filled
 * by ae_generate_binimport_stub for the module it writes. */
typedef struct { char* cname; char* module; char* name; } AeQualStruct;
static AeQualStruct* s_qs = NULL;
static int s_qs_count = 0;
#define AE_QS_NEEDED_MAX 64
static char* s_qs_needed[AE_QS_NEEDED_MAX];
static int s_qs_needed_count = 0;

static void ae_qs_reset(void) {
    for (int i = 0; i < s_qs_count; i++) {
        free(s_qs[i].cname);
        free(s_qs[i].module);
        free(s_qs[i].name);
    }
    free(s_qs);
    s_qs = NULL;
    s_qs_count = 0;
    for (int i = 0; i < s_qs_needed_count; i++) free(s_qs_needed[i]);
    s_qs_needed_count = 0;
}

/* The alias a stub imports `module` under, on the heap. */
static char* ae_qs_alias(const char* module) {
    char* out = ae_path_printf("aebi_%s", module);
    for (char* p = out; *p; p++) if (*p == '.') *p = '_';
    return out;
}

static void ae_qs_need(const char* module) {
    for (int i = 0; i < s_qs_needed_count; i++)
        if (strcmp(s_qs_needed[i], module) == 0) return;
    if (s_qs_needed_count < AE_QS_NEEDED_MAX)
        s_qs_needed[s_qs_needed_count++] = ae_path_printf("%s", module);
}

/* `text`, the stub of `module` as written with the catalog's C names,
 * with each package struct's C name spelled as the stub's code must: its
 * source name in its own module, `<alias>.<Name>` in another (noted in
 * s_qs_needed). String literals and comments are left as they are. Returns
 * a malloc'd string. */
static char* ae_binimport_qualify(const char* text, const char* module) {
    size_t cap = strlen(text) * 2 + 64, len = 0;
    char* out = malloc(cap);
    if (!out) return NULL;
#define AE_QS_PUT(ptr, n) do { \
        size_t n_ = (n); \
        if (len + n_ + 1 > cap) { while (len + n_ + 1 > cap) cap *= 2; out = realloc(out, cap); } \
        memcpy(out + len, (ptr), n_); len += n_; \
    } while (0)
    const char* p = text;
    while (*p) {
        if (*p == '"') {
            const char* q = p + 1;
            while (*q && *q != '"') { if (*q == '\\' && q[1]) q++; q++; }
            if (*q) q++;
            AE_QS_PUT(p, (size_t)(q - p));
            p = q;
        } else if (p[0] == '/' && p[1] == '/') {
            const char* q = strchr(p, '\n');
            if (!q) q = p + strlen(p);
            AE_QS_PUT(p, (size_t)(q - p));
            p = q;
        } else if (isalpha((unsigned char)*p) || *p == '_') {
            const char* q = p;
            while (isalnum((unsigned char)*q) || *q == '_') q++;
            size_t n = (size_t)(q - p);
            const AeQualStruct* hit = NULL;
            /* `state: state` names a parameter, then its type. */
            const char* after = q;
            while (*after == ' ') after++;
            if (*after != ':' && (p == text || p[-1] != '.')) {
                for (int i = 0; i < s_qs_count && !hit; i++)
                    if (strlen(s_qs[i].cname) == n && strncmp(s_qs[i].cname, p, n) == 0)
                        hit = &s_qs[i];
            }
            if (!hit) {
                AE_QS_PUT(p, n);
            } else if (strcmp(hit->module, module) == 0) {
                AE_QS_PUT(hit->name, strlen(hit->name));
            } else {
                char* alias = ae_qs_alias(hit->module);
                ae_qs_need(hit->module);
                AE_QS_PUT(alias, strlen(alias));
                free(alias);
                AE_QS_PUT(".", 1);
                AE_QS_PUT(hit->name, strlen(hit->name));
            }
            p = q;
        } else {
            AE_QS_PUT(p, 1);
            p++;
        }
    }
#undef AE_QS_PUT
    out[len] = '\0';
    return out;
}

// dlopen `so_path`, read its aether_lib_meta catalog, and write an Aether
// interface stub to `out`. Returns 0 on success, -1 if the artifact has
// no readable metadata.
static int ae_generate_binimport_stub(const char* so_path, const char* module, FILE* out);
static void ae_note_embedded(const char* module, const char* so_path);   /* #4097 */

/* Does the catalog of `so_path` list `module` (schema >= 1.4)? */
static int ae_lib_provides_module(const char* so_path, const char* module) {
    AeCatalog cat;
    const _AeLibInfoMeta* m = ae_catalog_open(so_path, &cat, 0);
    int found = 0;
    if (m && ae_lib_meta_minor(m) >= 4) {
        for (int i = 0; !found && m->function_modules && i < m->function_count; i++)
            found = m->function_modules[i] && strcmp(m->function_modules[i], module) == 0;
        for (int i = 0; !found && m->constant_modules && i < m->constant_count; i++)
            found = m->constant_modules[i] && strcmp(m->constant_modules[i], module) == 0;
    }
    if (m && ae_lib_meta_minor(m) >= 18) {
        for (int i = 0; !found && i < m->enum_count; i++)
            found = strcmp(m->enum_modules[i], module) == 0;
    }
    if (m && ae_lib_meta_minor(m) >= 12 && m->struct_modules) {
        for (int i = 0; !found && i < m->struct_count; i++)
            found = m->struct_modules[i] && strcmp(m->struct_modules[i], module) == 0;
    }
    ae_catalog_close(&cat);
    return found;
}

/* #2931: the catalog's struct records, as aether_lib_strings.h reads them
 * (schema >= 1.3; an older catalog records none). */
typedef struct { const _AeLibInfoMeta* m; int minor; } AeLibStructs;

static const char* ae_lib_field_type(const void* ctx, const char* name, size_t len, int k) {
    const AeLibStructs* s = (const AeLibStructs*)ctx;
    if (s->minor < 3 || !s->m->structs) return NULL;
    for (int i = 0; i < s->m->struct_count; i++) {
        const _AeLibInfoStruct* st = &s->m->structs[i];
        if (!st->name || strlen(st->name) != len || strncmp(st->name, name, len) != 0) continue;
        if (k >= st->field_count || !st->fields) return NULL;
        return st->fields[k].type ? st->fields[k].type : "";
    }
    return NULL;
}

/* The type a signature passes that holds a counted string, NULL when there
 * is none (aether_lib_signature_string_type). */
static const char* ae_signature_string_struct(const _AeLibInfoMeta* m, int minor,
                                              const char* sig, char* out, size_t cap) {
    AeLibStructs s = { m, minor };
    return aether_lib_signature_string_type(sig, ae_lib_field_type, &s, out, cap);
}

/* A package library imported by its own name, when none of its modules has
 * that name, is one module of all their functions. Two modules with a
 * function of one name leave that module with two of it, which was refused
 * as clauses of a function the program never wrote. Says which to import.
 * Asked where the stub gives each function a body (schema >= 1.10): an older
 * library's are bare externs, which may be declared twice. */
static int ae_refuse_package_as_module(const _AeLibInfoMeta* m, const char* so_path) {
    if (!m->function_modules || !m->functions) return 0;
    for (int i = 0; i < m->function_count; i++) {
        const char* a = m->functions[i].aether_name;
        const char* am = m->function_modules[i];
        if (!a || !am || !am[0]) continue;
        for (int k = 0; k < i; k++) {
            const char* b = m->functions[k].aether_name;
            const char* bm = m->function_modules[k];
            if (!b || !bm || !bm[0] || strcmp(a, b) != 0 || strcmp(am, bm) == 0) continue;
            fprintf(stderr, "Error: %s is a package of several modules, and `%s` is in both `%s` "
                            "and `%s`: import the modules the program uses, as in `import %s`\n",
                    so_path, a, bm, am, bm);
            return 1;
        }
    }
    return 0;
}

/* #2931, #2861: two copies of the runtime cannot free each other's counted
 * values. A string crosses as a copy; a struct or tuple holding strings (by
 * value or through a typed pointer, where the program's stores release the
 * library's strings) and a builder's config the library uses have no copy,
 * so a library that keeps its own runtime (every platform since #3481: on
 * ELF it no longer binds to the program's) has such an import refused,
 * naming the rebuild that gives both one runtime. 1 when it refused (the
 * caller ends the build, after closing the stub it was writing, #3485). */
static int ae_refuse_split_ownership(const _AeLibInfoMeta* m, int minor, const char* module,
                                      const char* so_path) {
    char ty[200];
    int refused = 0;
    for (int i = 0; i < m->function_count && m->functions; i++) {
        const _AeLibInfoFn* f = &m->functions[i];
        if (!f->aether_name) continue;
        if (module && !(minor >= 4 && m->function_modules && m->function_modules[i] &&
                        strcmp(m->function_modules[i], module) == 0)) continue;
        const char* sig = (minor >= 3 && m->source_signatures && m->source_signatures[i])
                          ? m->source_signatures[i] : f->signature;
        const char* st = ae_signature_string_struct(m, minor, sig, ty, sizeof(ty));
        if (st) {
            fprintf(stderr, "Error: %s: `%s` passes %s, which holds strings, between the program "
                            "and the library's own copy of the runtime\n", so_path, f->aether_name, st);
            refused = 1;
            continue;
        }
        /* #4158: a slice result hands over the reference its buffer's
         * count gives it, which the program's runtime cannot give back. */
        const char* sl = aether_lib_signature_slice_result(sig, ty, sizeof(ty));
        if (sl) {
            fprintf(stderr, "Error: %s: `%s` returns %s, whose buffer the library's own copy of "
                            "the runtime counts, to the program\n", so_path, f->aether_name, sl);
            refused = 1;
        }
    }
    for (int i = 0; i < m->closure_count && m->closures; i++) {
        const _AeLibInfoClosure* c = &m->closures[i];
        if (!c->role || strcmp(c->role, "builder") != 0 || !c->name) continue;
        const char* cmod = (minor >= 6 && m->closure_modules && m->closure_modules[i])
                           ? m->closure_modules[i] : "";
        if (module ? strcmp(cmod, module) != 0 : cmod[0] != '\0') continue;
        const char* st = ae_signature_string_struct(m, minor, c->signature, ty, sizeof(ty));
        if (st) {
            fprintf(stderr, "Error: %s: builder `%s` passes %s, which holds strings, between the "
                            "program and the library's own copy of the runtime\n",
                    so_path, c->name, st);
            refused = 1;
        }
        if (!(minor >= 8 && m->closure_config_unused && m->closure_config_unused[i])) {
            fprintf(stderr, "Error: %s: builder `%s` uses its config, which the program's "
                            "runtime makes, from the library's own copy of the runtime\n",
                    so_path, c->name);
            refused = 1;
        }
    }
    if (refused) {
        fprintf(stderr, "       Each copy of the runtime frees only what it made. Rebuild the "
                        "library with\n       `ae build --emit=lib --shared-runtime` so it runs "
                        "on the program's runtime.\n");
    }
    return refused;
}

/* `module` NULL: the whole catalog (a bare import of a one-module
 * library). Otherwise only the functions and constants of that module of
 * a package library (#2297); struct records are shared by all its
 * modules and always declared. */
/* 1 when `sig` names `word` as a whole identifier (`Unit`, not `Units`). */
static int ae_sig_names_word(const char* sig, const char* word) {
    if (!sig || !word || !word[0]) return 0;
    size_t n = strlen(word);
    for (const char* p = strstr(sig, word); p; p = strstr(p + 1, word)) {
        int before = p > sig && (isalnum((unsigned char)p[-1]) || p[-1] == '_' || p[-1] == '.');
        int after = isalnum((unsigned char)p[n]) || p[n] == '_';
        if (!before && !after) return 1;
    }
    return 0;
}

static int ae_generate_binimport_stub(const char* so_path, const char* module, FILE* out) {
    const char* target = ae_import_target();
    AeCatalog cat;
    /* Why it does not load is said, or the import fails as "no module of
     * that name" with the library right there: one whose dependencies the
     * loader cannot find (an older release's shared runtime, linked to a
     * system libfyaml). */
    const _AeLibInfoMeta* m = ae_catalog_open(so_path, &cat, !target);
    if (!m) {
        if (!target) return -1;
        fprintf(stderr, "Error: %s has no interface ae can read without loading it, which an import\n"
                        "       into a build for %s needs. Rebuild the library with this Aether.\n",
                so_path, g_build_target);
        return 2;
    }
    /* #2957: refused before anything of it is used or declared. A refusal
     * returns 2, and the caller ends the build once the stub it was writing
     * is closed and removed (#3485: exiting here left the file open, so
     * Windows could not remove its directory). */
    if (ae_lib_check_compat(m, so_path) != 0) { ae_catalog_close(&cat); return 2; }
    if (ae_lib_meta_minor(m) >= 15 && m->embedded_modules) {
        for (int i = 0; i < m->embedded_count; i++)
            if (m->embedded_modules[i]) ae_note_embedded(m->embedded_modules[i], so_path);
    }

    fprintf(out, "// Auto-generated Aether interface for %s\n", so_path);
    fprintf(out, "// Synthesized by `ae` from the artifact's aether_lib_meta\n");
    fprintf(out, "// catalog (schema %s). Do not edit; regenerated each build.\n",
            m->schema_version ? m->schema_version : "?");
    fprintf(out, "import std.map\n");
    int minor = ae_lib_meta_minor(m);
    /* #4107: params, args and ret hold what one signature of this catalog
     * renders to, so they are sized by its longest. At fixed sizes a long
     * export's argument list was cut mid-name, and the stub of every
     * export of the module failed to parse. */
    size_t sig_cap = 0;
    for (int i = 0; i < m->function_count && m->functions; i++) {
        size_t c = ae_split_signature_cap(m->functions[i].signature);
        if (c > sig_cap) sig_cap = c;
        if (minor >= 3 && m->source_signatures) {
            c = ae_split_signature_cap(m->source_signatures[i]);
            if (c > sig_cap) sig_cap = c;
        }
    }
    for (int i = 0; i < m->closure_count && m->closures; i++) {
        size_t c = ae_split_signature_cap(m->closures[i].signature);
        if (c > sig_cap) sig_cap = c;
    }
    if (sig_cap < 256) sig_cap = 256;
    char* params = malloc(sig_cap);
    char* args = malloc(sig_cap);
    char* ret = malloc(sig_cap);
    if (!params || !args || !ret) {
        free(params); free(args); free(ret);
        ae_catalog_close(&cat);
        return -1;
    }
    /* #4102 (schema >= 1.14): an export taking std.quote's Tree, which a
     * trailing quote is given as, needs the type in the stub's scope. */
    for (int i = 0; minor >= 14 && i < m->function_count && m->functions &&
                    m->source_signatures; i++) {
        if (module && !(m->function_modules && m->function_modules[i] &&
                        strcmp(m->function_modules[i], module) == 0)) continue;
        const char* ss = m->source_signatures[i];
        if (ss && strstr(ss, "quote.Tree")) { fprintf(out, "import std.quote\n"); break; }
    }
    fprintf(out, "\n");

    ae_qs_reset();
    int qualified = module && minor >= 12 && m->struct_modules && m->struct_names;
    for (int i = 0; qualified && i < m->struct_count && m->structs; i++) {
        const char* sm = m->struct_modules[i];
        if (!sm || !sm[0] || !m->structs[i].name || !m->struct_names[i]) continue;
        s_qs = realloc(s_qs, (size_t)(s_qs_count + 1) * sizeof(AeQualStruct));
        s_qs[s_qs_count].cname = strdup(m->structs[i].name);
        s_qs[s_qs_count].module = strdup(sm);
        s_qs[s_qs_count].name = strdup(m->struct_names[i]);
        s_qs_count++;
    }

    /* 1.18 (#4260): and an enum's. */
    for (int i = 0; module && minor >= 18 && i < m->enum_count; i++) {
        if (!m->enum_modules[i][0]) continue;
        s_qs = realloc(s_qs, (size_t)(s_qs_count + 1) * sizeof(AeQualStruct));
        s_qs[s_qs_count].cname = strdup(m->enum_names[i]);
        s_qs[s_qs_count].module = strdup(m->enum_modules[i]);
        s_qs[s_qs_count].name = strdup(m->enum_source_names[i]);
        s_qs_count++;
    }

    /* 1.17: a call default may name a function of another module of the
     * package, by its symbol without `aether_`. */
    for (int i = 0; module && minor >= 17 && m->function_modules && i < m->function_count && m->functions; i++) {
        const _AeLibInfoFn* f = &m->functions[i];
        const char* fm = m->function_modules[i];
        if (!f->aether_name || !f->c_symbol || !fm || !fm[0] || strcmp(fm, module) == 0 ||
            strncmp(f->c_symbol, "aether_", 7) != 0) continue;
        s_qs = realloc(s_qs, (size_t)(s_qs_count + 1) * sizeof(AeQualStruct));
        s_qs[s_qs_count].cname = strdup(f->c_symbol + 7);
        s_qs[s_qs_count].module = strdup(fm);
        s_qs[s_qs_count].name = strdup(f->aether_name);
        s_qs_count++;
    }

    /* #2297: a library linked against the shared runtime (schema >= 1.5)
     * makes the program link it too: they must run on one runtime. */
    if (target && minor >= 5 && m->runtime && strcmp(m->runtime, "shared") == 0) {
        fprintf(stderr, "Error: %s links the shared runtime, which a build for %s has none of.\n"
                        "       Build the library without --shared-runtime.\n", so_path, g_build_target);
        free(params); free(args); free(ret);
        ae_catalog_close(&cat);
        return 2;
    }
    if (minor >= 5 && m->runtime && strcmp(m->runtime, "shared") == 0) {
        g_binimport_shared_rt++;
        if (!g_shared_runtime && tc.verbose)
            fprintf(stderr, "ae: %s links the shared runtime; so will this build\n", so_path);
        if (!g_shared_runtime) g_binimport_chose_shared = true;
        g_shared_runtime = true;
    } else {
        g_binimport_static_rt++;
        const char* base = strrchr(so_path, '/');
        base = base ? base + 1 : so_path;
        size_t ol = strlen(g_binimport_static_names);
        snprintf(g_binimport_static_names + ol, sizeof(g_binimport_static_names) - ol,
                 "%s%s", ol ? ", " : "", base);
    }

    /* #2297: a library that runs actors (schema >= 1.7) needs the program
     * to run the scheduler, and drain it before exiting. */
    if (minor >= 7 && m->actors) {
        g_binimport_actors = true;
        int shared = minor >= 5 && m->runtime && strcmp(m->runtime, "shared") == 0;
        const char* base = strrchr(so_path, '/');
        base = base ? base + 1 : so_path;
        /* A package library's stub is generated once per module it serves. */
        if (!shared && !strstr(g_binimport_static_actor_names, base)) {
            size_t ol = strlen(g_binimport_static_actor_names);
            snprintf(g_binimport_static_actor_names + ol,
                     sizeof(g_binimport_static_actor_names) - ol,
                     "%s%s", ol ? ", " : "", base);
        }
    }

    /* #4260 (schema >= 1.18): the enums, first: a struct's field may be one.
     * One of another module of the package is declared in that module's stub. */
    for (int i = 0; minor >= 18 && i < m->enum_count; i++) {
        if (module && m->enum_modules[i][0] && strcmp(m->enum_modules[i], module) != 0) continue;
        fprintf(out, "enum %s { %s }\n", m->enum_names[i], m->enum_members[i]);
    }

    // Struct records (schema >= 1.3, #2297) → the struct declarations the
    // exports use, field for field. The importer's codegen lays them out
    // exactly as the library's did, so values, typed pointers and field
    // access all cross. Emitted first: the externs below name them.
    for (int i = 0; minor >= 3 && i < m->struct_count && m->structs; i++) {
        const _AeLibInfoStruct* st = &m->structs[i];
        if (!st->name || !st->name[0]) continue;
        /* 1.12: a struct of another module of the package is declared in
         * that module's stub, and named here through an import of it. */
        if (qualified && m->struct_modules[i] && m->struct_modules[i][0] &&
            strcmp(m->struct_modules[i], module) != 0) continue;
        const char* kind = st->kind ? st->kind : "";
        if (strcmp(kind, "extern_packed") == 0)
            fprintf(out, "\nextern struct %s @packed {\n", st->name);
        else if (strcmp(kind, "extern") == 0)
            fprintf(out, "\nextern struct %s {\n", st->name);
        else
            fprintf(out, "\nstruct %s {\n", st->name);
        for (int k = 0; k < st->field_count && st->fields; k++) {
            const _AeLibInfoField* fd = &st->fields[k];
            if (!fd->name || !fd->name[0] || !fd->type) continue;
            fprintf(out, "    %s%s: %s\n",
                    (fd->flags && strcmp(fd->flags, "using") == 0) ? "using " : "",
                    fd->name, fd->type);
        }
        fprintf(out, "}\n");
    }
    if (minor >= 3 && m->struct_count > 0) fprintf(out, "\n");

    /* #4101, #4102 (schema >= 1.14): the distinct types the library
     * exports, declared as its source declares them, so a program keeps
     * their identity and cast rules (`7 as Unit`, never an `int` given as
     * one). In a package library a module's stub declares its own, and any
     * of another module its exports name. A signature that names
     * std.quote's Tree has the stub import std.quote. */
    if (minor >= 14) {
        int declared = 0;
        for (int i = 0; i < m->distinct_count && m->distinct_names && m->distinct_bases; i++) {
            const char* dn = m->distinct_names[i];
            const char* db = m->distinct_bases[i];
            if (!dn || !dn[0] || !db || !db[0]) continue;
            int wanted = 1;
            if (module) {
                const char* dm = m->distinct_modules ? m->distinct_modules[i] : NULL;
                wanted = dm && strcmp(dm, module) == 0;
                for (int k = 0; !wanted && k < m->function_count && m->source_signatures; k++) {
                    if (!(m->function_modules && m->function_modules[k] &&
                          strcmp(m->function_modules[k], module) == 0)) continue;
                    wanted = ae_sig_names_word(m->source_signatures[k], dn);
                }
                /* 1.17: or a field of one of its structs does. */
                for (int k = 0; !wanted && minor >= 17 && k < m->struct_count && m->structs; k++) {
                    const _AeLibInfoStruct* st = &m->structs[k];
                    if (qualified && m->struct_modules[k] && m->struct_modules[k][0] &&
                        strcmp(m->struct_modules[k], module) != 0) continue;
                    for (int q = 0; !wanted && q < st->field_count && st->fields; q++)
                        wanted = ae_sig_names_word(st->fields[q].type, dn);
                }
            }
            if (!wanted) continue;
            fprintf(out, "type %s = distinct %s\n", dn, db);
            declared++;
        }
        if (declared) fprintf(out, "\n");
    }

    /* #2931: a string an export returns is handed over (schema >= 1.9). */
    int shared_rt = minor >= 5 && m->runtime && strcmp(m->runtime, "shared") == 0;
    if (!module && minor >= 10 && m->outcome && m->outcome[0] &&
        ae_refuse_package_as_module(m, so_path)) {
        free(params); free(args); free(ret);
        ae_catalog_close(&cat);
        return 2;
    }
    if (!shared_rt && ae_refuse_split_ownership(m, minor, module, so_path)) {
        free(params); free(args); free(ret);
        ae_catalog_close(&cat);
        return 2;
    }
    int strings_handed = minor >= 9 && m->string_release && m->string_release[0];
    if (strings_handed && !shared_rt) {
        fprintf(out, "@extern(\"aether_string_import\") __aes_import(s: @aether ptr) -> string @heap\n");
        fprintf(out, "@extern(\"%s\") __aes_release(s: @aether ptr)\n\n", m->string_release);
    }

    /* #2956: every export runs in an execution frame, so a panic in it ends
     * the call with an outcome instead of the process. After each call the
     * stub reads the outcome from the library's own runtime (which may not
     * be the program's), records it in the program's (std.host's
     * last_outcome) and raises a failure again as a panic with the same
     * reason, which a `try` around the call catches. */
    s_aeo_check = minor >= 10 && m->outcome && m->outcome[0];
    if (s_aeo_check) {
        fprintf(out, "@extern(\"%s\") __aeo_code() -> int\n", m->outcome);
        fprintf(out, "@extern(\"%s_text\") __aeo_text() -> string\n", m->outcome);
        fprintf(out, "@extern(\"aether_exec_note_outcome\") __aeo_note(outcome: int, text: string)\n");
        fprintf(out, "fn __aeo_check() {\n"
                     "    oc = __aeo_code()\n"
                     "    __aeo_note(oc, __aeo_text())\n"
                     "    if oc != 0 {\n"
                     "        panic(\"${__aeo_text()}\")\n"
                     "    }\n"
                     "}\n\n");
    }

    // Function-table exports → `@extern("<c_symbol>") <name>(params) -> ret`.
    for (int i = 0; i < m->function_count && m->functions; i++) {
        const _AeLibInfoFn* f = &m->functions[i];
        if (!f->aether_name || !f->c_symbol) continue;
        if (module && !(minor >= 4 && m->function_modules && m->function_modules[i] &&
                        strcmp(m->function_modules[i], module) == 0)) continue;
        /* #4138: a @quotable export's tree, which the compiler reads from
         * the reserved `__aeq_` const beside the function, so a quoted
         * call to it builds the tree a source build does. Hex text, which
         * needs no escaping; anything else is written as "", which the
         * compiler refuses as an unreadable tree (E0806), so the stub
         * never takes text it did not check. */
        if (minor >= 16 && m->quote_trees && m->quote_trees[i]) {
            const char* qt = m->quote_trees[i];
            size_t qn = strspn(qt, "0123456789abcdef");
            fprintf(out, "const __aeq_%s = \"%s\"\n", f->aether_name, qt[qn] ? "" : qt);
        }
        /* The source signature (schema >= 1.3) keeps typed pointers,
         * structs and function pointers that the display signature
         * flattens to `ptr`; it is already `(name: T, ...) -> R`. It
         * spells a parameter's `@keep` and `@into` too (#3013), which an
         * extern takes as they are, so the importer is checked against
         * them as a source import is. */
        const char* ssig = (minor >= 3 && m->source_signatures)
                           ? m->source_signatures[i] : NULL;
        if (ssig && ssig[0] == '(') {
            int depth = 0;
            const char* close = NULL;
            for (const char* q = ssig; *q; q++) {
                if (*q == '(') depth++;
                else if (*q == ')' && --depth == 0) { close = q; break; }
            }
            const char* arrow = close ? strstr(close, "->") : NULL;
            if (close && arrow) {
                const char* rt = arrow + 2;
                while (*rt == ' ') rt++;
                /* Escaping adds two backticks to a name of at least one
                 * byte followed by a colon: at most three times as long. */
                size_t esc_cap = (size_t)(close - ssig) * 3 + 16;
                char* escaped = malloc(esc_cap);
                if (!escaped) continue;
                ae_escape_param_names(ssig + 1, (int)(close - ssig - 1), escaped, esc_cap);
                int plen = (int)strlen(escaped);
                if (strings_handed && strcmp(rt, "string") == 0) {
                    char* ext_params = malloc((size_t)plen + 1);
                    if (ext_params) {
                        ae_param_names(escaped, args, sig_cap);
                        ae_strip_param_defaults(escaped, ext_params, (size_t)plen + 1);
                        char* ext_sl = ae_extern_slices(ext_params);
                        ae_emit_string_export(out, "", "", f->c_symbol, f->aether_name,
                                              f->aether_name, ext_sl ? ext_sl : ext_params,
                                              escaped, args, shared_rt);
                        free(ext_sl);
                    }
                    free(ext_params);
                    free(escaped);
                    continue;
                }
                if (s_aeo_check) {
                    ae_emit_checked_export(out, f->c_symbol, f->aether_name, escaped, rt);
                } else if (ae_params_have_defaults(escaped)) {
                    ae_emit_wrapped_export(out, f->c_symbol, f->aether_name, escaped, rt, 0);
                } else {
                    char* ext_sl = ae_extern_slices(escaped);
                    const char* ep = ext_sl ? ext_sl : escaped;
                    if (strcmp(rt, "void") == 0)
                        fprintf(out, "@extern(\"%s\") %s(%s)\n", f->c_symbol, f->aether_name, ep);
                    else {
                        char* hret = ae_heap_tuple(rt);
                        fprintf(out, "@extern(\"%s\") %s(%s) -> %s%s\n", f->c_symbol,
                                f->aether_name, ep, hret ? hret : rt, ae_result_attr(rt));
                        free(hret);
                    }
                    free(ext_sl);
                }
                free(escaped);
                continue;
            }
        }
        ae_split_signature(f->signature, params, sig_cap, args, sig_cap, ret, sig_cap);
        if (strings_handed && strcmp(ret, "string") == 0) {
            ae_emit_string_export(out, "", "", f->c_symbol, f->aether_name, f->aether_name,
                                  params, params, args, shared_rt);
        } else if (s_aeo_check) {
            ae_emit_checked_export(out, f->c_symbol, f->aether_name, params, ret);
        } else if (strcmp(ret, "void") == 0) {
            fprintf(out, "@extern(\"%s\") %s(%s)\n", f->c_symbol, f->aether_name, params);
        } else {
            char* hret = ae_heap_tuple(ret);
            fprintf(out, "@extern(\"%s\") %s(%s) -> %s%s\n", f->c_symbol, f->aether_name,
                    params, hret ? hret : ret, ae_result_attr(ret));
            free(hret);
        }
    }

    // Constant-table exports → a plain `const NAME = <value>` line per
    // catalog constant (schema >= 1.2). The catalog `value` is already a
    // source-ready Aether literal (quoted+escaped for strings, verbatim for
    // numbers/bools), so it drops in after `const NAME = `. The existing
    // source-import machinery then namespaces it as `<module>.NAME` for free —
    // no call-site changes for consumers. Guarded on the typed pointer so a
    // "1.0"/"1.1" artifact (no constant slot) emits nothing here.
    for (int i = 0; i < m->constant_count && m->constants; i++) {
        const _AeLibInfoConst* k = &m->constants[i];
        /* A value the library's compiler could not fold to a literal is ""
         * (emit-lib.md): `const NAME =` with nothing after it ended the
         * stub's parse there, so such a constant is left out. */
        if (!k->name || !k->value || !k->value[0]) continue;
        if (module && !(minor >= 4 && m->constant_modules && m->constant_modules[i] &&
                        strcmp(m->constant_modules[i], module) == 0)) continue;
        fprintf(out, "const %s = %s\n", k->name, k->value);
    }

    // Builder DSL entry points → an extern forwarder taking the trailing
    // `_builder` config map plus a `builder` wrapper that the consumer's
    // call site drives with a trailing block. The library function's bare
    // symbol has the shape `<name>(<params>, void* _builder)` (the builder
    // config map is passed as the final argument).
    for (int i = 0; i < m->closure_count && m->closures; i++) {
        const _AeLibInfoClosure* c = &m->closures[i];
        if (!c->role || strcmp(c->role, "builder") != 0 || !c->name || !c->name[0]) continue;
        /* A package library's builder (schema >= 1.6, #2349) belongs to a
         * module and is exported as aether_<module, dots as _>__<name>; a
         * module stub takes only its own. A single-module library exports a
         * builder under its own name. */
        const char* cmod = (minor >= 6 && m->closure_modules && m->closure_modules[i])
                           ? m->closure_modules[i] : "";
        char csym[512];
        if (module) {
            if (strcmp(cmod, module) != 0) continue;
            int n = snprintf(csym, sizeof(csym), "aether_%s__%s", module, c->name);
            if (n < 0 || (size_t)n >= sizeof(csym)) continue;
            for (char* q = csym + 7; *q && q < csym + 7 + strlen(module); q++)
                if (*q == '.') *q = '_';
        } else {
            if (cmod[0]) continue;
            snprintf(csym, sizeof(csym), "%s", c->name);
        }
        ae_split_signature(c->signature, params, sig_cap, args, sig_cap, ret, sig_cap);
        int is_void = (strcmp(ret, "void") == 0);
        const char* comma = params[0] ? ", " : "";
        const char* acomma = args[0] ? ", " : "";
        /* #2860: a builder that never uses its config (schema >= 1.8) is
         * passed none, so the stub never names `_builder` and releases the
         * program's config itself, on the program's runtime that made it. */
        int config_unused = minor >= 8 && m->closure_config_unused &&
                            m->closure_config_unused[i];
        /* Schema 1.13: a builder declared `with <factory>` has its config
         * made by that export of its own module, declared above, as a call
         * from source has; the program's codegen then releases it through
         * the `<stem>_free` export beside a `<stem>_new` factory when the
         * block is left early. Without the factory the call made a map, and
         * the block's calls took it for the factory's object. A builder
         * whose factory the stub cannot declare is left out, never given a
         * map: the rest of the library stays usable, and a call of that
         * builder names no function, after the warning saying why. */
        const char* factory = (minor >= 13 && m->closure_factories &&
                               m->closure_factories[i] && m->closure_factories[i][0])
                              ? m->closure_factories[i] : NULL;
        char with[300] = "";
        if (factory) {
            int declared = 0;
            for (int k = 0; k < m->function_count && m->functions && !declared; k++) {
                const _AeLibInfoFn* f = &m->functions[k];
                if (!f->aether_name || strcmp(f->aether_name, factory) != 0) continue;
                const char* fmod = (minor >= 4 && m->function_modules && m->function_modules[k])
                                   ? m->function_modules[k] : "";
                if (module ? strcmp(fmod, module) == 0 : fmod[0] == '\0') declared = 1;
            }
            if (!declared) {
                fprintf(stderr, "Warning: %s: builder `%s` makes its config with `%s`, which the "
                                "library does not export%s%s, so it cannot be called\n"
                                "       Export `%s` from the builder's module, and rebuild the library.\n",
                        so_path, c->name, factory, module ? " from " : "", module ? module : "",
                        factory);
                continue;
            }
            snprintf(with, sizeof(with), " with %s", factory);
        }
        if (strings_handed && strcmp(ret, "string") == 0) {
            char* ext_params = ae_path_printf("%s%s_builder: ptr", params, comma);
            char* call_args = ae_path_printf("%s%s%s", args, acomma,
                                             config_unused ? "null" : "_builder");
            char aeb[300];
            snprintf(aeb, sizeof(aeb), "__aeb_%s", c->name);
            fprintf(out, "\n");
            ae_emit_string_export(out, "builder ", with, csym, aeb, c->name,
                                  ext_params, params, call_args, shared_rt);
            free(ext_params);
            free(call_args);
            continue;
        }
        fprintf(out, "\n@extern(\"%s\") __aeb_%s(%s%s_builder: ptr)%s%s\n",
                csym, c->name, params, comma,
                is_void ? "" : " -> ", is_void ? "" : ret);
        fprintf(out, "builder %s(%s)%s {\n", c->name, params, with);
        if (s_aeo_check) {
            fprintf(out, "    %s__aeb_%s(%s%s%s)\n    __aeo_check()\n%s",
                    is_void ? "" : "_aex_r = ", c->name, args, acomma,
                    config_unused ? "null" : "_builder", is_void ? "" : "    return _aex_r\n");
        } else {
            fprintf(out, "    %s__aeb_%s(%s%s%s)\n",
                    is_void ? "" : "return ", c->name, args, acomma,
                    config_unused ? "null" : "_builder");
        }
        fprintf(out, "}\n");
    }
    s_aeo_check = 0;

    free(params); free(args); free(ret);
    ae_catalog_close(&cat);  // m points into the library; everything was emitted above.
    return 0;
}

// True if a *source* module named `mod` resolves on the current search
// path (CWD, src/, and each --lib dir). Mirrors the compiler's local
// resolver closely enough to decide "source vs binary" for a bare import.
// Resolve source module `mod` to its file path (`<base>/<mod>.ae` or
// `<base>/<mod>/module.ae`), probing `.`, `src`, then every --lib/dependency
// dir, the same order source-import resolution uses. Returns the path in a
// string the caller frees, NULL when there is none. Whole however long the
// --lib directory (#2543): a 1200-byte probe cut a longer one, and a source
// module there was taken for absent, or for a binary import.
static char* ae_source_module_path(const char* mod) {
    const char* bases[3 + AETHER_LIB_DIRS_MAX];
    int nb = 0;
    bases[nb++] = ".";
    bases[nb++] = "src";
    const char* chain[AETHER_LIB_DIRS_MAX + 1];
    int nc = tc_lib_chain(chain);   /* lib/ first, #3504 */
    for (int i = 0; i < nc; i++) bases[nb++] = chain[i];
    for (int b = 0; b < nb; b++) {
        char* p = ae_path_printf("%s/%s.ae", bases[b], mod);
        if (path_exists(p)) return p;
        free(p);
        p = ae_path_printf("%s/%s/module.ae", bases[b], mod);
        if (path_exists(p)) return p;
        free(p);
    }
    return NULL;
}

// Locate a binary artifact for module `mod` (libMOD.so / MOD.so /
// libMOD.dylib / MOD.dylib) on the search path. Both extensions are
// tried on every POSIX platform: a shared object is identified by its
// contents, not its suffix, and `ae build --emit=lib -o libfoo.so`
// produces a `.so`-named artifact even on macOS — dlopen and the linker
// accept it regardless. macOS-native `.dylib` is tried first there.
// Returns the resolved path in a string the caller frees, NULL when there
// is none; whole, as ae_source_module_path's (#2543).
//
// A cross build looks for the target's: a program for Linux built on a Mac
// links the .so, whichever of the two is there.
static char* ae_find_binimport_so(const char* mod) {
    const char* exts[] = {
#if defined(_WIN32)
        ".dll", NULL
#elif defined(__APPLE__)
        ".dylib", ".so"
#else
        ".so", ".dylib"
#endif
    };
    if (ae_import_target()) {
        exts[0] = shared_lib_ext_for(g_build_target);
        exts[1] = NULL;
    }
    const char* dirs[2 + AETHER_LIB_DIRS_MAX];
    int nd = 0;
    dirs[nd++] = ".";
    const char* chain[AETHER_LIB_DIRS_MAX + 1];
    int nc = tc_lib_chain(chain);   /* lib/ first, #3504 */
    for (int i = 0; i < nc; i++) {
        dirs[nd++] = chain[i];
    }
    for (int d = 0; d < nd; d++) {
        for (size_t e = 0; e < sizeof(exts)/sizeof(exts[0]) && exts[e]; e++) {
            char* p = ae_path_printf("%s/lib%s%s", dirs[d], mod, exts[e]);
            if (path_exists(p)) return p;
            free(p);
            p = ae_path_printf("%s/%s%s", dirs[d], mod, exts[e]);
            if (path_exists(p)) return p;
            free(p);
        }
    }
    return NULL;
}

// Resolve `path` to an absolute path (best-effort) for use in -rpath and
// on the link line, so the produced binary finds the .so at run time
// regardless of the cwd it is launched from.
// Returned in a string the caller frees, whole (#2543).
static char* ae_abspath(const char* path) {
#ifdef _WIN32
    char* out = _fullpath(NULL, path, 0);
    if (!out) out = ae_path_printf("%s", path);
    for (char* q = out; *q; q++) if (*q == '\\') *q = '/';
    return out;
#else
    char* rp = realpath(path, NULL);
    return rp ? rp : ae_path_printf("%s", path);
#endif
}

// Scan `main_file` for `import <bare>` statements that resolve to a
// binary artifact rather than source, generate an interface stub for
// each into a shared temp dir (prepended to the module search path), and
// record the artifact on the link line. Best-effort: any failure leaves
// the build to proceed (and fail later) as an all-source build would.
// Synthesize the interface stub for a binary-package module `mod` whose
// artifact is at `so_path`, make it resolvable, and record the .so + rpath on
// the link line. `stubdir` is the shared temp dir (created lazily on first use,
// so an all-source build makes none). Returns 0 on success, -1 on a hard error.
/* The stub directories this run made, removed when ae exits (#2620): each is
 * read by the compile ae runs next and by nothing after. Left behind, every
 * build that imported a binary package added one to the temp directory for
 * good (889 on one Windows CI machine). */
static char** g_binimport_stubdirs = NULL;
static int g_binimport_stubdir_count = 0;

void ae_remove_tree(const char* path) {
#ifdef _WIN32
    /* A junction or a directory symlink carries FILE_ATTRIBUTE_DIRECTORY as
     * well as FILE_ATTRIBUTE_REPARSE_POINT. Descending into one deleted what
     * it points at: a toolchain directory that was a junction to a Zig the
     * user installed elsewhere had that Zig emptied when `ae toolchain zig`
     * replaced it. A reparse point is removed as the link it is
     * (RemoveDirectory on a directory link, DeleteFile on a file link),
     * which leaves its target alone, as lstat does on POSIX. */
    DWORD top = GetFileAttributesA(path);
    if (top != INVALID_FILE_ATTRIBUTES && (top & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (top & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(path);
        else DeleteFileA(path);
        return;
    }
    char* pattern = ae_path_printf("%s/*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    free(pattern);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            char* child = ae_path_printf("%s/%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(child);
                else DeleteFileA(child);
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ae_remove_tree(child);
            } else {
                DeleteFileA(child);
            }
            free(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
#else
    DIR* d = opendir(path);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char* child = ae_path_printf("%s/%s", path, e->d_name);
            struct stat st;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) ae_remove_tree(child);
            else unlink(child);
            free(child);
        }
        closedir(d);
    }
    rmdir(path);
#endif
}

/* One for each of them, whole however long the paths; the caller frees it. */
static char* ae_binimport_stub_flags(void) {
    char* out = ae_path_printf("%s", "");
    for (int i = 0; i < g_binimport_stubdir_count; i++) {
        char* more = ae_path_printf("%s \"--binimport-stub-dir=%s\"", out, g_binimport_stubdirs[i]);
        free(out);
        out = more;
    }
    return out;
}

static void ae_remove_binimport_stubdirs(void) {
    for (int i = 0; i < g_binimport_stubdir_count; i++) {
        ae_remove_tree(g_binimport_stubdirs[i]);
        free(g_binimport_stubdirs[i]);
    }
    free(g_binimport_stubdirs);
    g_binimport_stubdirs = NULL;
    g_binimport_stubdir_count = 0;
}

static void ae_note_binimport_stubdir(const char* stubdir) {
    static bool at_exit = false;
    if (!at_exit) atexit(ae_remove_binimport_stubdirs);
    at_exit = true;
    char** grown = realloc(g_binimport_stubdirs,
                           sizeof(char*) * (size_t)(g_binimport_stubdir_count + 1));
    if (!grown) { fprintf(stderr, "Error: out of memory.\n"); exit(1); }
    g_binimport_stubdirs = grown;
    g_binimport_stubdirs[g_binimport_stubdir_count++] = ae_path_printf("%s", stubdir);
}

/* #4097: the libraries this build links, by path, so a module one of
 * them exports (`--package host,shared`) resolves to it although its name
 * is not the library's; and the dotted imports that named no source nor
 * library when first met, tried against them once every import is seen. */
#define AE_BOUND_LIBS_MAX 64
static char* g_bound_libs[AE_BOUND_LIBS_MAX];
static int g_bound_lib_count = 0;
static char* g_unbound_mods[AE_BOUND_LIBS_MAX];
static int g_unbound_mod_count = 0;

/* #4097: a module whose state an imported library compiled in, and the
 * library (schema >= 1.15), checked once every import is resolved. */
typedef struct { char* module; char* so_path; } AeEmbedded;
static AeEmbedded g_embedded[AE_BOUND_LIBS_MAX];
static int g_embedded_count = 0;

static void ae_note_embedded(const char* module, const char* so_path) {
    for (int i = 0; i < g_embedded_count; i++)
        if (strcmp(g_embedded[i].module, module) == 0 && strcmp(g_embedded[i].so_path, so_path) == 0)
            return;
    if (g_embedded_count < AE_BOUND_LIBS_MAX) {
        g_embedded[g_embedded_count].module = strdup(module);
        g_embedded[g_embedded_count].so_path = strdup(so_path);
        g_embedded_count++;
    }
}

static void ae_note_bound_lib(const char* so_path) {
    for (int i = 0; i < g_bound_lib_count; i++)
        if (strcmp(g_bound_libs[i], so_path) == 0) return;
    if (g_bound_lib_count < AE_BOUND_LIBS_MAX) g_bound_libs[g_bound_lib_count++] = strdup(so_path);
}

static void ae_note_unbound_mod(const char* mod) {
    for (int i = 0; i < g_unbound_mod_count; i++)
        if (strcmp(g_unbound_mods[i], mod) == 0) return;
    if (g_unbound_mod_count < AE_BOUND_LIBS_MAX) g_unbound_mods[g_unbound_mod_count++] = strdup(mod);
}

static int ae_emit_binimport_stub(const char* mod, const char* so_path,
                                  char* stubdir, size_t stubdir_cap) {
    if (!stubdir[0]) {
#ifdef _WIN32
        /* No mkdtemp: a pid-and-counter name under %TEMP%, created fresh. */
        static int seq = 0;
        for (int tries = 0; tries < 100; tries++) {
            snprintf(stubdir, stubdir_cap, "%s/ae-binimport-%d-%d",
                     get_temp_dir(), (int)getpid(), seq++);
            for (char* q = stubdir; *q; q++) if (*q == '\\') *q = '/';
            if (_mkdir(stubdir) == 0) break;
            stubdir[0] = '\0';
        }
        if (!stubdir[0]) return -1;
#else
        snprintf(stubdir, stubdir_cap, "%s/ae-binimport-XXXXXX", get_temp_dir());
        if (!mkdtemp(stubdir)) { stubdir[0] = '\0'; return -1; }
#endif
        ae_note_binimport_stubdir(stubdir);
    }
    /* A dotted module of a package library (#2297) is the stub
     * `<stubdir>/a/b/c/module.ae`, where `import a.b.c` resolves; a bare
     * module is `<stubdir>/<mod>.ae`, as before. */
    int dotted = strchr(mod, '.') != NULL;
    char stub_path[1024];
    if (dotted) {
        char rel[512];
        snprintf(rel, sizeof(rel), "%s", mod);
        for (char* p = rel; *p; p++) if (*p == '.') *p = '/';
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s/", stubdir);
        size_t base_len = strlen(sub);
        for (const char* p = rel; ; p++) {
            if (*p == '/' || *p == '\0') {
                /* Create each level: <stubdir>/a, <stubdir>/a/b, ... */
                size_t seg = (size_t)(p - rel);
                snprintf(sub + base_len, sizeof(sub) - base_len, "%.*s", (int)seg, rel);
                mkdir_p(sub);
                if (*p == '\0') break;
            }
        }
        snprintf(stub_path, sizeof(stub_path), "%s/%s/module.ae", stubdir, rel);
    } else {
        snprintf(stub_path, sizeof(stub_path), "%s/%s.ae", stubdir, mod);
    }
    /* Written with the catalog's C names first; a 1.12 package library's
     * stub then has its structs spelled as the module's code spells them
     * (ae_binimport_qualify), which may import other modules' stubs. */
    char raw_path[1100];
    snprintf(raw_path, sizeof(raw_path), "%s.raw", stub_path);
    FILE* sf = fopen(raw_path, "w");
    if (!sf) return 0;   /* best-effort: leave the build to fail later */
    /* A package library's stub serves one of its modules, dotted or not
     * (#4107: a package's undotted module, `sample`, was written as a
     * single-module library's stub, so its structs kept their C names,
     * sample__Value, and `sample.Value` named no type). A library that
     * records no modules is the one module it is. */
    int scoped = dotted || ae_lib_provides_module(so_path, mod);
    int rc = ae_generate_binimport_stub(so_path, scoped ? mod : NULL, sf);
    if (rc == 0) ae_note_bound_lib(so_path);
    fclose(sf);
    char* needed[AE_QS_NEEDED_MAX];
    int needed_count = 0;
    if (rc == 0) {
        char* text = NULL;
        FILE* rf = fopen(raw_path, "rb");
        if (rf) {
            fseek(rf, 0, SEEK_END);
            long n = ftell(rf);
            fseek(rf, 0, SEEK_SET);
            text = malloc((size_t)n + 1);
            if (text) text[fread(text, 1, (size_t)n, rf)] = '\0';
            fclose(rf);
        }
        char* final = (text && s_qs_count > 0 && scoped) ? ae_binimport_qualify(text, mod) : NULL;
        FILE* of = text ? fopen(stub_path, "w") : NULL;
        if (of) {
            if (final) {
                for (int i = 0; i < s_qs_needed_count; i++) {
                    char* alias = ae_qs_alias(s_qs_needed[i]);
                    fprintf(of, "import %s as %s\n", s_qs_needed[i], alias);
                    free(alias);
                    needed[needed_count++] = ae_path_printf("%s", s_qs_needed[i]);
                }
            }
            fputs(final ? final : text, of);
            fclose(of);
        } else {
            rc = -1;
        }
        free(final);
        free(text);
    }
    remove(raw_path);
    ae_qs_reset();
    if (rc != 0) {
        remove(stub_path);
        for (int i = 0; i < needed_count; i++) free(needed[i]);
    }
    if (rc == 2) {   /* refused, and said why */
        g_binimport_refused = true;
        return -1;
    }
    if (rc != 0) return 0;
    /* The stubs of the modules this one's structs come from, when the
     * program does not import them itself. Each exists before its own
     * imports are followed, so a cycle ends. */
    for (int i = 0; i < needed_count; i++) {
        char* rel = ae_path_printf("%s", needed[i]);
        for (char* p = rel; *p; p++) if (*p == '.') *p = '/';
        char* other = ae_path_printf("%s/%s/module.ae", stubdir, rel);
        struct stat ost;
        if (!g_binimport_refused && stat(other, &ost) != 0)
            ae_emit_binimport_stub(needed[i], so_path, stubdir, stubdir_cap);
        free(other);
        free(rel);
        free(needed[i]);
    }
    if (g_binimport_refused) return -1;

    // Make the stub resolvable and link the artifact (absolute path +
    // rpath so the produced binary finds it at run time). The .so runs on
    // the runtime it carries (-Bsymbolic on ELF, #3481), or on the shared
    // runtime when it was built with --shared-runtime.
    tc_lib_dir_append_one(stubdir);
    char* abs_so = ae_abspath(so_path);
    char* dir = ae_path_printf("%s", abs_so);
    char* slash = strrchr(dir, '/');
    if (slash) *slash = '\0';
    // Emit the rpath UNQUOTED — `-Wl,-rpath,<dir>`, parallel to the
    // unquoted `-L%s` this file already uses. Quoting it
    // (`-Wl,-rpath,"<dir>"`) leaked literal quote characters into the
    // recorded rpath on macOS (`dyld: tried '"/.../tmp"/lib.dylib'`),
    // so the dylib — whose install name `ae build --emit=lib` rewrites
    // to `@rpath/<base>` on macOS — was never found at run time.
    // Module/lib/temp dirs don't contain spaces, same assumption -L
    // relies on. The .so itself stays quoted (it's a plain input file
    // and links fine on both platforms).
    /* One -rpath per directory: two libraries side by side (an engine and
     * a script built against it) share one, and macOS ld warns about every
     * duplicate ("duplicate -rpath ... ignored"). */
    /* A package library serves several imported modules: link it once. */
    char* so_quoted = ae_path_printf(" \"%s\"", abs_so);
    int linked = strstr(binimport_link(), so_quoted) != NULL;
    free(so_quoted);
    if (linked) {
        if (tc.verbose) {
            fprintf(stderr, "ae: binary import '%s' -> %s (stub %s)\n", mod, abs_so, stub_path);
        }
        free(abs_so);
        free(dir);
        return 0;
    }
    /* A program records the name the library gives itself, and looks for a
     * file of that name. */
    AeElfDynamic elf;
    if (ae_elf_dynamic(abs_so, &elf) && elf.soname[0]) {
        char* own = ae_path_printf("%s/%s", dir, elf.soname);
        if (!path_exists(own))
            fprintf(stderr, "Warning: %s names itself %s, so the program will look for a file of that\n"
                            "         name. Build it with `-o` the name it is used under, or keep a copy\n"
                            "         named %s beside it.\n", abs_so, elf.soname, elf.soname);
        free(own);
    }
    if (ae_import_target()) {
        /* This machine's directories mean nothing on the target: the program
         * looks beside itself. A Windows one does so unasked. */
        const char* ext = shared_lib_ext_for(g_build_target);
        const char* beside = strcmp(ext, ".dll") == 0 ? ""
                           : strcmp(ext, ".dylib") == 0 ? " -Wl,-rpath,@loader_path"
                                                        : " -Wl,-rpath,$ORIGIN";
        /* zig links a DLL by its import library, <stem>.lib, which a cross
         * build of the library writes beside it. */
        char* input = ae_path_printf("%s", abs_so);
        if (!beside[0]) {
            size_t stem = strlen(input) - strlen(ext);
            memcpy(input + stem, ".lib", sizeof(".lib"));
            if (!path_exists(input)) {
                fprintf(stderr, "Error: %s has no import library beside it (%s), which a build for %s\n"
                                "       links. `ae build --target=%s --emit=lib` writes both.\n",
                        abs_so, input, g_build_target, g_build_target);
                free(input);
                free(abs_so);
                free(dir);
                g_binimport_refused = true;
                return -1;
            }
        }
        if (!strstr(binimport_link(), input))
            ae_path_appendf(&g_binimport_link, " \"%s\"%s", input,
                            strstr(binimport_link(), " -Wl,-rpath,") ? "" : beside);
        free(input);
        if (tc.verbose)
            fprintf(stderr, "ae: binary import '%s' -> %s (stub %s)\n", mod, abs_so, stub_path);
        free(abs_so);
        free(dir);
        return 0;
    }
    if (!g_binimport_dirs || !strstr(g_binimport_dirs, dir))
        ae_path_appendf(&g_binimport_dirs, "%s%s", g_binimport_dirs ? ";" : "", dir);
#ifdef _WIN32
    /* PE has no rpath: GNU ld links the DLL directly, and ae stages it next
     * to the output (ae_stage_windows_dlls) or puts its directory on `ae
     * run`'s PATH. */
    ae_path_appendf(&g_binimport_link, " \"%s\"", abs_so);
    if (tc.verbose)
        fprintf(stderr, "ae: binary import '%s' -> %s (stub %s)\n", mod, abs_so, stub_path);
    free(abs_so);
    free(dir);
    return 0;
#else
    char* rpath_flag = ae_path_printf(" -Wl,-rpath,%s", dir);
    const char* hit = strstr(binimport_link(), rpath_flag);
    int rpath_seen = 0;
    while (hit) {
        char after = hit[strlen(rpath_flag)];
        if (after == '\0' || after == ' ') { rpath_seen = 1; break; }
        hit = strstr(hit + 1, rpath_flag);
    }
    ae_path_appendf(&g_binimport_link, " \"%s\"%s", abs_so, rpath_seen ? "" : rpath_flag);
    if (tc.verbose) {
        fprintf(stderr, "ae: binary import '%s' -> %s (stub %s)\n",
                mod, abs_so, stub_path);
    }
    free(rpath_flag);
    free(abs_so);
    free(dir);
    return 0;
#endif
}

// Scan one `.ae` file's `import` lines for binary-package imports, recursing
// into the SOURCE modules it imports so an `import <binpkg>` in a non-entry
// module (a wrapper/adapter) is discovered too — the prepass must see the whole
// import graph, not just the entry file. `visited` holds the resolved file
// paths already scanned (dedupe + cycle-break). `stubdir` is the shared stub
// dir, created lazily by ae_emit_binimport_stub.
/* The files the scan has read, grown as needed: a cap of 512 stopped the
 * scan there without a word, and a binary import in a module past it was
 * never linked (#2546). The set itself breaks cycles. */
typedef struct { char** paths; int count; int cap; } BinimportVisited;

static void ae_scan_binary_imports(const char* file, char* stubdir,
                                   size_t stubdir_cap,
                                   BinimportVisited* visited) {
    // Mark this file visited (by its path as given; the entry uses the passed
    // spelling, recursions use the resolved path — both are stable enough to
    // break cycles and avoid rescanning the same module twice).
    for (int i = 0; i < visited->count; i++) {
        if (strcmp(visited->paths[i], file) == 0) return;
    }
    if (visited->count == visited->cap) {
        int cap = visited->cap ? visited->cap * 2 : 64;
        char** grown = (char**)realloc(visited->paths, (size_t)cap * sizeof(char*));
        if (!grown) {
            fprintf(stderr, "Error: out of memory scanning the imports of %s\n", file);
            exit(1);
        }
        visited->paths = grown;
        visited->cap = cap;
    }
    /* The whole path (#2543): two cut to one spelling were one file. */
    visited->paths[visited->count++] = ae_path_printf("%s", file);

    FILE* f = fopen(file, "r");
    if (!f) return;
    /* Whole lines, and four names of up to a line's length: the module, its
     * slashed path, a package prefix and that package's library name. Fixed
     * 256-byte copies cut a longer name to another module (#2546). */
    char* line = NULL;
    size_t line_cap = 0;
    char* names = NULL;
    size_t names_cap = 0;
    int first_line = 1;
    while (!g_binimport_refused && ae_read_line(f, &line, &line_cap) > 0) {
        /* #2999: a byte order mark starting the file is no part of it. */
        size_t bom = first_line ? aether_source_bom_length(line) : 0;
        first_line = 0;
        size_t span = strlen(line) + 1;
        if (4 * span > names_cap) {
            char* grown = (char*)realloc(names, 4 * span);
            if (!grown) {
                fprintf(stderr, "Error: out of memory scanning the imports of %s\n", file);
                exit(1);
            }
            names = grown;
            names_cap = 4 * span;
        }
        char* mod = names;
        char* slashed = names + span;
        char* pkgname = names + 2 * span;
        char* libname = names + 3 * span;
        const char* p = line + bom;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "import", 6) != 0 || (p[6] != ' ' && p[6] != '\t')) continue;
        p += 6;
        while (*p == ' ' || *p == '\t') p++;
        // Read the whole module token, INCLUDING dots: a bare name (`validate`)
        // OR a dotted package path (`harness.components.phone.validate`). We
        // must follow dotted source imports too, or a binary import nested
        // inside a dotted-path module is never discovered (a wrapper reached as
        // `import foo.validate`). The dotted NAME is still never a binary-import
        // candidate itself — a binary import is always a bare name — so only the
        // recursion into its file changes.
        size_t mi = 0;
        int dotted = 0;
        while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.')) {
            if (*p == '.') dotted = 1;
            mod[mi++] = *p++;
        }
        mod[mi] = '\0';
        if (mi == 0) continue;

        char* src_path;
        if (dotted) {
            // A dotted package import: resolve `a.b.c` -> `a/b/c` and recurse
            // into that source file (a/b/c.ae or a/b/c/module.ae) so a binary
            // import inside it is seen. A dotted name is never a binary import,
            // so if it does not resolve to a source file there is nothing to do.
            for (size_t k = 0; k < mi; k++) slashed[k] = (mod[k] == '.') ? '/' : mod[k];
            slashed[mi] = '\0';
            if ((src_path = ae_source_module_path(slashed)) != NULL) {
                ae_scan_binary_imports(src_path, stubdir, stubdir_cap, visited);
                free(src_path);
                continue;
            }
            /* #2297: no source -- a module of a package library? The
             * library of package `a.b` is lib<a_b>; try each proper prefix
             * of the import, longest first, and take the one whose catalog
             * lists this module. */
            memcpy(pkgname, mod, mi + 1);
            int bound = 0;
            for (;;) {
                char* last = strrchr(pkgname, '.');
                if (!last) break;
                *last = '\0';
                memcpy(libname, pkgname, (size_t)(last - pkgname) + 1);
                for (char* q = libname; *q; q++) if (*q == '.') *q = '_';
                char* so_path = ae_find_binimport_so(libname);
                if (so_path && ae_lib_provides_module(so_path, mod)) {
                    bound = 1;
                    int failed = ae_emit_binimport_stub(mod, so_path, stubdir, stubdir_cap) != 0;
                    free(so_path);
                    if (failed) {
                        free(line);
                        free(names);
                        fclose(f);
                        return;
                    }
                    break;
                }
                free(so_path);
            }
            /* No prefix library lists it: perhaps one this build links
             * exports it, found or not yet (#4097). */
            if (!bound) ae_note_unbound_mod(mod);
            continue;
        }

        // A flat source module: recurse into its file so a binary import nested
        // inside it (a wrapper importing the binary package) is discovered.
        if ((src_path = ae_source_module_path(mod)) != NULL) {
            ae_scan_binary_imports(src_path, stubdir, stubdir_cap, visited);
            free(src_path);
            continue;
        }

        // Not a source module — a binary-package import if a .so is on the path.
        char* so_path = ae_find_binimport_so(mod);
        if (!so_path) continue;
        int failed = ae_emit_binimport_stub(mod, so_path, stubdir, stubdir_cap) != 0;
        free(so_path);
        if (failed) break;
    }
    free(line);
    free(names);
    fclose(f);
}

/* Forget the libraries of the build before this one in the process: `ae
 * test` builds one program per test, and one that imports a compiled package
 * must not link it into the next (#4261). */
static void ae_forget_binary_imports(void) {
    for (int i = 0; i < g_binimport_stubdir_count; i++) {
        char* dir = aether_lib_path_normalize(g_binimport_stubdirs[i]);
        for (int k = 0; dir && k < tc.lib_dir_count; k++) {
            if (strcmp(tc.lib_dirs[k], dir) != 0) continue;
            free(tc.lib_dirs[k]);
            tc.lib_dir_count--;
            memmove(&tc.lib_dirs[k], &tc.lib_dirs[k + 1],
                    sizeof(tc.lib_dirs[0]) * (size_t)(tc.lib_dir_count - k));
            break;
        }
        free(dir);
    }
    ae_remove_binimport_stubdirs();
    free(g_binimport_link);
    g_binimport_link = NULL;
    free(g_binimport_dirs);
    g_binimport_dirs = NULL;
    g_binimport_shared_rt = 0;
    g_binimport_static_rt = 0;
    g_binimport_static_names[0] = '\0';
    g_binimport_static_actor_names[0] = '\0';
    g_binimport_actors = false;
    g_binimport_refused = false;
    if (g_binimport_chose_shared) g_shared_runtime = false;
    g_binimport_chose_shared = false;
    while (g_bound_lib_count > 0) free(g_bound_libs[--g_bound_lib_count]);
    while (g_unbound_mod_count > 0) free(g_unbound_mods[--g_unbound_mod_count]);
    while (g_embedded_count > 0) {
        g_embedded_count--;
        free(g_embedded[g_embedded_count].module);
        free(g_embedded[g_embedded_count].so_path);
    }
}

/* Find the compiled packages the program `main_file` imports, write their
 * interface stubs and record what the build links for them. Returns false
 * when one was refused, which has said why. */
static bool prepare_binary_imports(const char* main_file) {
    ae_forget_binary_imports();
    char stubdir[256] = "";
    BinimportVisited visited = { NULL, 0, 0 };
    ae_scan_binary_imports(main_file, stubdir, sizeof(stubdir), &visited);
    /* #4097: a dotted import neither source nor a library of its own name
     * provides, from a library the build links (`--package host,shared`
     * exports shared.counter from libhost). Its stub may import more. */
    for (int u = 0; !g_binimport_refused && u < g_unbound_mod_count; u++) {
        for (int b = 0; b < g_bound_lib_count; b++) {
            if (!ae_lib_provides_module(g_bound_libs[b], g_unbound_mods[u])) continue;
            ae_emit_binimport_stub(g_unbound_mods[u], g_bound_libs[b], stubdir, sizeof(stubdir));
            break;
        }
    }
    if (g_binimport_refused) {
        for (int i = 0; i < visited.count; i++) free(visited.paths[i]);
        free(visited.paths);
        return false;
    }
    /* #4097: one module's state twice. A library compiled it in, and the
     * program compiles it from source as well, or another library also
     * compiled it in: each copy has its own `var`s, and a value one side
     * stores the other never reads. The library may mean to keep it
     * private, so this warns; `--package <pkg>,<dep>` shares it. */
    for (int e = 0; e < g_embedded_count; e++) {
        const char* em = g_embedded[e].module;
        char* rel = ae_path_printf("%s", em);
        for (char* q = rel; *q; q++) if (*q == '.') *q = '/';
        char* src = ae_source_module_path(rel);
        free(rel);
        int from_source = 0;
        for (int v = 0; src && v < visited.count && !from_source; v++)
            from_source = strcmp(visited.paths[v], src) == 0;
        free(src);
        const char* other = NULL;
        for (int k = 0; k < e && !other; k++)
            if (strcmp(g_embedded[k].module, em) == 0) other = g_embedded[k].so_path;
        if (!from_source && !other) continue;
        const char* lib = g_embedded[e].so_path;
        const char* base = strrchr(lib, '/');
        base = base ? base + 1 : lib;
        if (from_source)
            fprintf(stderr,
                "Warning: %s compiled in module %s, which this program compiles from source too:\n"
                "         each has its own copy of the module's state, so what one stores the\n"
                "         other does not see. To share one copy, build the library with\n"
                "             ae build --emit=lib --package <its package>,%s\n"
                "         and leave %s's source off this program's path, so it is imported\n"
                "         from the library.\n",
                base, em, em, em);
        else
            fprintf(stderr,
                "Warning: %s and %s each compiled in module %s, so each has its own copy of\n"
                "         the module's state. To share one copy, build one of them with\n"
                "             ae build --emit=lib --package <its package>,%s\n"
                "         and the other against it.\n",
                strrchr(other, '/') ? strrchr(other, '/') + 1 : other, base, em, em);
    }
    for (int i = 0; i < visited.count; i++) free(visited.paths[i]);
    free(visited.paths);
    /* One runtime or none: a library that carries its own (static) runtime
     * next to one built on the shared runtime would split panics and
     * scheduler state between them. */
    if (g_binimport_shared_rt > 0 && g_binimport_static_rt > 0) {
        fprintf(stderr,
            "Warning: %s %s built with a static runtime while another import uses the\n"
            "         shared one; rebuild %s with `ae build --emit=lib --shared-runtime`\n"
            "         so the program and its libraries run on one runtime.\n",
            g_binimport_static_names, g_binimport_static_rt > 1 ? "were" : "was",
            g_binimport_static_rt > 1 ? "them" : "it");
    }
    /* A static-runtime library's actors run on the library's own scheduler
     * (on every platform since #3481), which the program's exit does not
     * drain: a message still in flight when main() returns is not
     * delivered. */
    if (g_binimport_static_actor_names[0]) {
        fprintf(stderr,
            "Warning: %s runs actors on its own static runtime, so messages still in flight\n"
            "         when the program exits are not delivered; rebuild it with\n"
            "         `ae build --emit=lib --shared-runtime` to run them on the program's.\n",
            g_binimport_static_actor_names);
    }
    return true;
}

/* #2297: Windows has no rpath. After a link that names DLLs (binary imports,
 * the shared runtime), copy each next to the output, the first place the
 * loader looks, unless it is already there. */
static void ae_stage_windows_dlls(const char* out_file) {
#ifdef _WIN32
    char* out_dir = ae_abspath(out_file);
    char* slash = strrchr(out_dir, '/');
    if (slash) *slash = '\0'; else { free(out_dir); out_dir = ae_path_printf("."); }

    /* The binary imports: each "<path>" in the link fragment, whole (#2543). */
    const char* p = binimport_link();
    while ((p = strchr(p, '"')) != NULL) {
        const char* e = strchr(p + 1, '"');
        if (!e) break;
        char* src = ae_path_printf("%.*s", (int)(e - p - 1), p + 1);
        p = e + 1;
        const char* base = strrchr(src, '/');
        base = base ? base + 1 : src;
        char* dst = ae_path_printf("%s/%s", out_dir, base);
        if (!paths_same(src, dst)) copy_file(src, dst);
        free(dst);
        free(src);
    }
    if (g_shared_runtime) {
        char dir[sizeof(tc.lib) + 8];
        if (ae_shared_runtime(dir, sizeof(dir))) {
            char* src = ae_path_printf("%s/aether.dll", dir);
            char* dst = ae_path_printf("%s/aether.dll", out_dir);
            if (!paths_same(src, dst)) copy_file(src, dst);
            free(dst);
            free(src);
        }
    }
    free(out_dir);
#else
    (void)out_file;
#endif
}

/* #2297: the binary libraries a build links, as cache-key salt: each one's
 * path, size and modification time. A program that imports a library must
 * not be served from the cache after the library was rebuilt (its catalog,
 * and so the interface the program was compiled against, may differ), nor a
 * static build for a shared-runtime one. */
static char* ae_binimport_salt(void) {
    /* Whole, however many libraries (#2546): a 2900-byte buffer cut the
     * list, and two builds linking libraries past the cut shared a key. A
     * string the caller frees; NULL when out of memory. */
    char* out = ae_strdup_printf("%s", g_shared_runtime ? "+shared-runtime" : "");
    const char* p = binimport_link();
    while (out && (p = strchr(p, '"')) != NULL) {
        const char* e = strchr(p + 1, '"');
        if (!e) break;
        char* path = ae_path_printf("%.*s", (int)(e - p - 1), p + 1);
        p = e + 1;
        struct stat st;
        char* next = stat(path, &st) == 0
            ? ae_strdup_printf("%s+lib:%s:%lld:%lld", out, path,
                               (long long)st.st_size, (long long)st.st_mtime)
            : ae_strdup_printf("%s+lib:%s", out, path);
        free(path);
        free(out);
        out = next;
    }
    return out;
}

/* #2297: `ae run` launches the program where it was built (a temp or cache
 * dir); on Windows, put the imported libraries' and the shared runtime's
 * directories at the front of PATH so the loader finds them there. */
static void ae_windows_dll_path_for_run(void) {
#ifdef _WIN32
    char* dirs = ae_path_printf("%s", g_binimport_dirs ? g_binimport_dirs : "");
    if (g_shared_runtime) {
        char dir[sizeof(tc.lib) + 8];
        if (ae_shared_runtime(dir, sizeof(dir)))
            ae_path_appendf(&dirs, "%s%s", dirs[0] ? ";" : "", dir);
    }
    if (dirs[0]) {
        const char* old = getenv("PATH");
        char* path = ae_path_printf("%s%s%s", dirs, old ? ";" : "", old ? old : "");
        ae_set_env("PATH", path);
        free(path);
    }
    free(dirs);
#endif
}

/* ---- #2297: a package's modules ----
 *
 * A package `<pkg>` lives in `<root>/<pkg as path>/`, where root is `.`,
 * `src` or a --lib / dependency dir, the places a dotted import resolves
 * from. Its modules are that directory if it holds a module.ae, and every
 * directory below it that does (`ae3d/core/module.ae` is `ae3d.core`).
 *
 * The names are heap strings in a list that grows (#2862): a module's name
 * was built in a 256-byte buffer, and a longer one was cut and then
 * imported under the cut name; past 512 modules the rest were dropped. */
typedef struct {
    char** names;
    int count;
    int cap;
} AePkgModules;

static void ae_pkg_add(AePkgModules* mods, const char* modname) {
    for (int i = 0; i < mods->count; i++)
        if (strcmp(mods->names[i], modname) == 0) return;
    if (mods->count == mods->cap) {
        int cap = mods->cap ? mods->cap * 2 : 32;
        char** grown = realloc(mods->names, sizeof(char*) * (size_t)cap);
        if (!grown) {
            fprintf(stderr, "Error: out of memory listing the package's modules\n");
            exit(1);
        }
        mods->names = grown;
        mods->cap = cap;
    }
    mods->names[mods->count++] = ae_path_printf("%s", modname);
}

static void ae_pkg_free(AePkgModules* mods) {
    for (int i = 0; i < mods->count; i++) free(mods->names[i]);
    free(mods->names);
}

static int ae_pkg_name_cmp(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

static void ae_pkg_collect(const char* dir, const char* modname, AePkgModules* mods) {
    /* Paths below a --lib dir are built whole (#2543). */
    char* probe = ae_path_printf("%s/module.ae", dir);
    if (path_exists(probe)) ae_pkg_add(mods, modname);
    free(probe);
#ifdef _WIN32
    char* pattern = ae_path_printf("%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char* name = fd.cFileName;
        if (name[0] == '.') continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        char* child = ae_path_printf("%s/%s", dir, name);
        char* childmod = ae_path_printf("%s.%s", modname, name);
        ae_pkg_collect(child, childmod, mods);
        free(childmod);
        free(child);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        const char* name = ent->d_name;
        if (name[0] == '.') continue;
        char* child = ae_path_printf("%s/%s", dir, name);
        struct stat st;
        if (stat(child, &st) != 0 || !S_ISDIR(st.st_mode)) { free(child); continue; }
        char* childmod = ae_path_printf("%s.%s", modname, name);
        ae_pkg_collect(child, childmod, mods);
        free(childmod);
        free(child);
    }
    closedir(d);
#endif
}

/* #2899: the staging directory of `--package`, removed when ae exits. Every
 * build ended with its ae-package-<pid> directory left in the temp directory,
 * on success and on failure: nothing removed it. Exit is the one point every
 * path of the build reaches (a return from main or an exit()), as for the
 * runtime object directory (g_rt_obj_dir). ae handles no signal during a
 * build, so an interrupted one ends without running exit handlers, here as
 * for that directory. The path is kept whole, however long: a fixed buffer
 * cut a long one short, and the tree removed would have been a prefix of it
 * (#2899 review). */
static char* g_package_dir = NULL;

static void ae_remove_package_dir(void) {
    if (g_package_dir) ae_remove_tree(g_package_dir);
    free(g_package_dir);
    g_package_dir = NULL;
}

static void ae_note_package_dir(const char* dir) {
    if (!g_package_dir) atexit(ae_remove_package_dir);
    free(g_package_dir);
    g_package_dir = strdup(dir);
}

/* Write an entry that imports every module of `pkg` (sorted, so the build is
 * reproducible) to a temp file named after the package, so the library's
 * default name is lib<pkg>. Returns 0, or -1 with the reason printed. */
/* #4097: `pkg` may list several packages, `host,shared`: the library is
 * the first's, and exports the modules of each (a dependency whose state
 * it and its importers share). */
static int ae_package_entry(const char* pkg, char* out, size_t outcap) {
    AePkgModules mods = {0};
    const char* roots[3 + AETHER_LIB_DIRS_MAX];
    int nr = 0;
    roots[nr++] = ".";
    roots[nr++] = "src";
    const char* chain[AETHER_LIB_DIRS_MAX + 1];
    int nc = tc_lib_chain(chain);   /* lib/ first, #3504 */
    for (int i = 0; i < nc; i++)
        roots[nr++] = chain[i];
    const char* found_root = NULL;
    for (const char* each = pkg; *each;) {
        const char* end = strchr(each, ',');
        char one[256];
        snprintf(one, sizeof(one), "%.*s", (int)(end ? (size_t)(end - each) : strlen(each)), each);
        char rel[256];
        snprintf(rel, sizeof(rel), "%s", one);
        for (char* p = rel; *p; p++) if (*p == '.') *p = '/';
        int before = mods.count;
        const char* root = NULL;
        for (int r = 0; r < nr && !root; r++) {
            char* dir = ae_path_printf("%s/%s", roots[r], rel);
            if (dir_exists(dir)) {
                ae_pkg_collect(dir, one, &mods);
                if (mods.count > before) root = roots[r];
            }
            free(dir);
        }
        if (!root) {
            fprintf(stderr, "Error: package '%s' has no modules: no %s/ directory holding a "
                            "module.ae under ., src or the --lib directories.\n", one, rel);
            ae_pkg_free(&mods);
            return -1;
        }
        /* The entry lives in a temp dir, so the root each was found under
         * must be on the search path for its imports to resolve. */
        if (!found_root || strcmp(found_root, root) != 0) {
            if (strcmp(root, ".") != 0 && strcmp(root, "src") != 0) {
                tc_lib_dir_append_one(root);
            } else {
                char* abs_root = ae_abspath(root);
                tc_lib_dir_append_one(abs_root);
                free(abs_root);
            }
        }
        if (!found_root) found_root = root;
        if (!end) break;
        each = end + 1;
    }
    qsort(mods.names, (size_t)mods.count, sizeof(char*), ae_pkg_name_cmp);

    char stem[256];
    snprintf(stem, sizeof(stem), "%.*s", (int)strcspn(pkg, ","), pkg);
    for (char* p = stem; *p; p++) if (*p == '.') *p = '_';
    /* A directory compiled from: inside the private temp directory, where
     * no one else can have made it first (#3745). */
    const char* ptmp = ae_private_temp_dir();
    if (!ptmp) {
        ae_pkg_free(&mods);
        return -1;
    }
    char* dir = ae_path_printf("%s/package", ptmp);
    mkdir_p(dir);
    ae_note_package_dir(dir);
    int fits = ae_sprintf(out, outcap, "%s/%s.ae", dir, stem) == 0;
    if (!fits) {
        fprintf(stderr, "Error: the package entry's path %s/%s.ae is longer than %zu bytes\n",
                dir, stem, outcap - 1);
        free(dir);
        ae_pkg_free(&mods);
        return -1;
    }
    free(dir);
    FILE* f = fopen(out, "w");
    if (!f) {
        fprintf(stderr, "Error: cannot write the package entry %s\n", out);
        ae_pkg_free(&mods);
        return -1;
    }
    fprintf(f, "// Synthesized by `ae build --emit=lib --package %s`: the package's\n", pkg);
    fprintf(f, "// %d modules, built as one library.\n", mods.count);
    for (int i = 0; i < mods.count; i++) fprintf(f, "import %s\n", mods.names[i]);
    fprintf(f, "\nmain() {}\n");
    fclose(f);
    if (tc.verbose) fprintf(stderr, "ae: package %s: %d modules from %s\n", pkg, mods.count, found_root);
    ae_pkg_free(&mods);
    return 0;
}

// Scan `main_file` for `import contrib.host.<lang>` statements and
// queue the matching bridge static archive onto the link line.
//
// The bridge .c (contrib/host/<lang>/aether_host_<lang>.c) compiles
// to libaether_host_<lang>.a (`make contrib`). Linking the .a is
// what supplies the BRIDGE's own ABI (`stunt_run`, `aether_host_run`).
// Without this scan, an import compiled because the module resolved,
// but failed at link (or at runtime) with an undefined bridge symbol,
// because the .a was never linked. Users had to repeat the import as
// `link_flags = "-laether_host_<lang>"` in aether.toml — busywork easily
// forgotten (the ctr_notes.md Bug 4 trace from 2026-06-03).
//
// The bridges left in this tree are `stunt` (the test double) and `aether`
// (Aether hosting Aether). The language bridges (Lua, Python, Tcl, Perl,
// Ruby, Duktape/JS, QuickJS, Go, TinyGo, Java, Factor, Racket, Rhombus) moved
// to github.com/aether-lang-dev/aether-guest-languages, imported as
// `import <lang>` after `ae add`, which builds its own C and does not come
// through here.
//
// Entry-file-only: only the top-level .ae passed to `ae build` /
// `ae run` is scanned. If a library you import in turn imports
// `contrib.host.<lang>`, you must still write the import yourself
// in your top-level file. Widening to transitive imports later is
// purely additive — same predicate, more files to scan.
//
// Hard error if the .a is missing (the user opted in via the
// import; silently dropping it just defers the failure to a more
// confusing runtime error). The two search paths mirror the two
// install layouts:
//   - install layout: <lib_dir>/libaether_host_<lang>.a
//     (Makefile install-contrib target installs here)
//   - dev layout:     <lib_dir>/contrib/libaether_host_<lang>.a
//     (`make contrib` builds here, without installing)
// where `lib_dir` is the directory containing libaether.a, same as
// build_gcc_cmd derives it from `tc.lib`.
//
// This used to be compiled out entirely on Windows, on the premise that "host
// bridges aren't compiled on the Windows matrix". They are, and only the
// AUTO-LINK was missing, which made every contrib host bridge unusable on
// Windows for a reason that had nothing to do with the bridges. The machinery
// is path and string handling, portable as-is.
static bool host_bridge_a_path(const char* lang, char* out, size_t outsz) {
    if (!tc.has_lib) return false;
    char lib_dir[1024];
    strncpy(lib_dir, tc.lib, sizeof(lib_dir) - 1);
    lib_dir[sizeof(lib_dir) - 1] = '\0';
    char* slash = strrchr(lib_dir, '/');
    if (slash) *slash = '\0';

    // Install layout: <lib_dir>/libaether_host_<lang>.a
    snprintf(out, outsz, "%s/libaether_host_%s.a", lib_dir, lang);
    if (path_exists(out)) return true;
    // Dev layout: <lib_dir>/contrib/libaether_host_<lang>.a (build/contrib/)
    snprintf(out, outsz, "%s/contrib/libaether_host_%s.a", lib_dir, lang);
    if (path_exists(out)) return true;
    return false;
}

/* Returns false when a bridge the program imports is not there, which has
 * said so. */
static bool prepare_host_bridge_imports(const char* main_file) {
    g_host_bridge_link[0] = '\0';   /* of this build alone (#4261) */
    FILE* f = fopen(main_file, "r");
    if (!f) return true;

    // Track which languages we've already queued so the same import
    // appearing twice doesn't double-link the .a (gcc would tolerate
    // it but the noise hides real problems).
    char seen[256] = "";

    char line[1024];
    int first_line = 1;
    while (fgets(line, sizeof(line), f)) {
        /* #2999: a byte order mark starting the file is no part of it. */
        const char* p = line + (first_line ? aether_source_bom_length(line) : 0);
        first_line = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "import", 6) != 0 || (p[6] != ' ' && p[6] != '\t')) continue;
        p += 6;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "contrib.host.", 13) != 0) continue;
        p += 13;
        // Extract <lang> — identifier chars only.
        char lang[64];
        size_t li = 0;
        while (*p && (isalnum((unsigned char)*p) || *p == '_') && li < sizeof(lang) - 1) {
            lang[li++] = *p++;
        }
        lang[li] = '\0';
        if (li == 0) continue;

        // Dedup against `seen` (space-delimited, surrounded by spaces
        // so "py" doesn't match "python").
        char needle[80];
        snprintf(needle, sizeof(needle), " %s ", lang);
        if (strstr(seen, needle)) continue;
        size_t soff = strlen(seen);
        snprintf(seen + soff, sizeof(seen) - soff, "%s%s ",
                 soff == 0 ? " " : "", lang);

        char a_path[1200];
        if (!host_bridge_a_path(lang, a_path, sizeof(a_path))) {
            fclose(f);
            fprintf(stderr,
                "ae: cannot find libaether_host_%s.a, required by "
                "`import contrib.host.%s` in %s.\n"
                "  Build the contrib bridges with `make contrib` (dev tree)\n"
                "  or `make install-contrib` (installed layout); the .a is\n"
                "  expected next to libaether.a or in a sibling contrib/ dir.\n",
                lang, lang, main_file);
            return false;
        }

        // Append the .a as a direct file path (more deterministic than
        // -L+-l in the build-tree case where multiple lib dirs might
        // shadow each other). gcc treats a bare .a on the command line
        // as an input archive, the way -laether_host_<lang> would.
        size_t off = strlen(g_host_bridge_link);
        snprintf(g_host_bridge_link + off,
                 sizeof(g_host_bridge_link) - off,
                 " \"%s\"", a_path);

        if (tc.verbose) {
            fprintf(stderr, "ae: host bridge 'contrib.host.%s' -> %s\n",
                    lang, a_path);
        }
    }
    fclose(f);
    return true;
}

// --------------------------------------------------------------------------
// Commands
// --------------------------------------------------------------------------

/* The argument vector that runs a program `ae run` just produced or found in
 * the cache: AE_TEST_RUNNER's words when it is set (wine, qemu-user, ...;
 * see test_runner_prefix), the exe, then every post-`--` argument exactly
 * as `ae` received it. A vector, not a command string, so an argument goes
 * through no tokenizer: its spaces, quotes and length reach the program as
 * given, where the string this replaced dropped the arguments past its
 * buffer and could not carry a double quote (#2534). One allocation,
 * released with free(); NULL when out of memory.
 *
 * CRITICAL: the cache-hit and cache-miss paths must both go through this. A
 * cache hit that ran the exe bare dropped every forwarded argument, so
 * `ae run supervisor.ae -- make -j8` worked once and then silently ran with an
 * empty argv on every later invocation. */
static char** build_run_argv(const char* exe, int argc, char** argv, int prog_args_start) {
    int nr = 0;
    char** runner = NULL;
    const char* r = test_runner_prefix();
    if (*r && !(runner = ae_split_command(r, &nr))) return NULL;
    int first = prog_args_start >= 0 ? prog_args_start : argc;
    int na = first < argc ? argc - first : 0;
    size_t bytes = strlen(exe) + 1;
    for (int i = 0; i < nr; i++) bytes += strlen(runner[i]) + 1;
    for (int i = 0; i < na; i++) bytes += strlen(argv[first + i]) + 1;
    size_t vec = (size_t)(nr + 1 + na + 1) * sizeof(char*);
    char** out = malloc(vec + bytes);
    if (out) {
        char* w = (char*)out + vec;
        int k = 0;
        for (int i = 0; i < nr + 1 + na; i++) {
            const char* a = i < nr ? runner[i] : i == nr ? exe : argv[first + i - nr - 1];
            size_t len = strlen(a) + 1;
            memcpy(w, a, len);
            out[k++] = w;
            w += len;
        }
        out[k] = NULL;
    }
    free(runner);
    return out;
}

static char* ae_binimport_salt(void);
/* `ae run`'s cache salt: "run", the checks asked for (they change the
 * emitted code), plus the binary libraries it links. A string
 * the caller frees; NULL when out of memory. */
static char* run_mode_salt(void) {
    char* libs = ae_binimport_salt();
    char* salt = libs ? ae_strdup_printf("run%s%s%s", g_stack_check ? "+stack" : "",
                                         g_null_check ? "+null" : "", libs) : NULL;
    free(libs);
    return salt;
}

// =============================================================================
// Per-command help (#2753)
//
// `ae <command> --help` (or -h) prints that command's usage on stdout and
// exits 0 without doing anything else. main() looks for the flag among the
// command's own arguments, up to a `--` (what follows belongs to the program
// `ae run` starts), before it dispatches, so no command gets to act on its
// arguments first. Inside a project `ae build --help` used to build it: the
// build skipped the flag as "consumed by the global pre-dispatch parse",
// which had never acted on it, and most other commands ran, installed,
// took "--help" for a name or reported it as an error instead. Every command
// `ae help` lists has an entry here; tests/integration/subcommand_help asks
// each one.
// =============================================================================

static void print_usage(void);
static void cflags_usage(void);
static void lib_path_usage(void);
static void fmt_usage(void);

static void build_usage(FILE* out) {
    fprintf(out, "Usage: ae build [file.ae | dir | bin-name] [options]\n");
    fprintf(out, "  Compile a program to an executable (or a library, with --emit). With no\n");
    fprintf(out, "  file, builds the project's src/main.ae; a bin-name is a [[bin]] of\n");
    fprintf(out, "  aether.toml.\n");
    fprintf(out, "\nOptions:\n");
    fprintf(out, "  -o <path>          Output path\n");
    fprintf(out, "  --bce-lines        Report bounds checks by source line on stderr\n");
    fprintf(out, "  --contract-lines   Report which contracts are proven and which are checked at run time\n");
    fprintf(out, "  --quick            Compile with -O0 -g for faster iteration (default: -O2)\n");
    fprintf(out, "  --profile          Compile with -O2 -g -fno-omit-frame-pointer (for perf/gdb)\n");
    fprintf(out, "  --stack-check      Panic, which try catches, when the stack is nearly used up\n");
    fprintf(out, "  --null-check       Panic, which try catches, at a field reached through a null pointer\n");
    fprintf(out, "  --size             Compile with -Oz -g0 and strip at link, for a shipped\n");
    fprintf(out, "                     artifact (biggest win on --target, where zig emits DWARF\n");
    fprintf(out, "                     by default: a wasm --emit=lib drops ~38x)\n");
    fprintf(out, "  --coverage         Instrument for gcov (compiles with -O0 -g)\n");
    fprintf(out, "  --trace            Compile message tracing in (run with AETHER_TRACE=<file>)\n");
    fprintf(out, "  --emit=<kind>      exe (default), lib, staticlib, both, obj or csrc\n");
    fprintf(out, "  --with=<caps>      Capabilities an --emit=lib library may use\n");
    fprintf(out, "  --export=<name>    Export one symbol from a library (repeatable);\n");
    fprintf(out, "                     --exports=a,b names several\n");
    fprintf(out, "  --package <name>   Build every module of a package into one library\n");
    fprintf(out, "  --units=<n>        Compile the generated C as n units in parallel, for a large\n");
    fprintf(out, "                     program or library (auto: from this machine's processors)\n");
    fprintf(out, "  --jobs=<n>         Run at most n C compilers at once (default: one a processor)\n");
    fprintf(out, "  --namespace <dir>  Build a namespace and its per-language SDKs\n");
    fprintf(out, "  --shared-runtime   Link against the shared runtime\n");
    fprintf(out, "  --extra <file.c>   Compile and link a C file too (repeatable)\n");
    fprintf(out, "  --lib <dir>        Add to the module search path, after the project's lib/\n");
    fprintf(out, "                     (repeatable, or %c-separated)\n",
            AETHER_LIB_PATH_SEP_CHAR);
    fprintf(out, "  --override <dep>=<path>  Use a local checkout for a dependency\n");
    fprintf(out, "  -D NAME            Declare a build symbol for `when defined(NAME)`\n");
    fprintf(out, "  --target <triple>  Cross-compile via zig cc: wasm, aarch64-macos, x86_64-macos,\n");
    fprintf(out, "             aarch64-linux, x86_64-linux (glibc; carries a GLIBC floor),\n");
    fprintf(out, "             aarch64-linux-musl, x86_64-linux-musl, riscv64-linux-musl,\n");
    fprintf(out, "             loongarch64-linux-musl (static; no libc floor),\n");
    fprintf(out, "             aarch64-freebsd, x86_64-freebsd,\n");
    fprintf(out, "             aarch64-linux-android (bionic, API 29+; AETHER_ANDROID_API to change),\n");
    fprintf(out, "             x86_64-windows, aarch64-windows (-> foo.exe; self-contained)\n");
    fprintf(out, "             (freebsd needs AETHER_SYSROOT=<base sysroot>; see aether-crossbuild)\n");
    fprintf(out, "             aarch64-ios, aarch64-ios-simulator, x86_64-ios-simulator,\n");
    fprintf(out, "             aarch64-ios-macabi, x86_64-ios-macabi (Mac Catalyst)\n");
    fprintf(out, "             (iOS uses Xcode/xcrun, not zig; macOS host only;\n");
    fprintf(out, "              --emit=lib gives a dylib, --emit=staticlib a .a -- an App\n");
    fprintf(out, "              Store build needs the .a, as iOS forbids 3rd-party dylibs;\n");
    fprintf(out, "              AETHER_IOS_MIN sets the deployment target, default 15.0\n");
    fprintf(out, "              for iOS; Catalyst 13.1 x86_64 / 14.0 arm64)\n");
}

static void add_usage(FILE* out) {
    fprintf(out, "Usage: ae add <host>/<user>/<repo>[@version] [--update] [--source] [--target <triple>]\n");
    fprintf(out, "Examples:\n");
    fprintf(out, "  ae add github.com/user/repo\n");
    fprintf(out, "  ae add github.com/user/repo@v1.2.0\n");
    fprintf(out, "  ae add gitlab.com/user/repo\n");
    fprintf(out, "  ae add github.com/user/repo@<full commit id>\n");
    fprintf(out, "  ae add github.com/user/repo@v1.3.0 --update\n");
    fprintf(out, "  ae add github.com/user/repo@v1.2.0 --target macos-arm64\n");
    fprintf(out, "\nThe package's source is the archive its forge serves for the tag or\n");
    fprintf(out, "commit (for its default branch, without @version); no git is needed. The hash\n");
    fprintf(out, "of the tree is pinned in aether.toml's [dependency-hashes]: a later\n");
    fprintf(out, "add must get the same tree, and a build refuses an installed package\n");
    fprintf(out, "that is not it. Without @version, the version aether.toml names is\n");
    fprintf(out, "installed. --update moves a pinned dependency to a new version or tree.\n");
    fprintf(out, "\nWith @version, a matching release artifact is preferred when the\n");
    fprintf(out, "package publishes one: a binary package (a released aether.toml with\n");
    fprintf(out, "a `binary` key naming a bare per-triple shared lib), else an archive\n");
    fprintf(out, "for this platform. A binary package REQUIRES a published .sha256 (an\n");
    fprintf(out, "unverifiable shared library is refused). --source takes the source\n");
    fprintf(out, "archive instead. --target <triple> fetches a FOREIGN platform's binary\n");
    fprintf(out, "package (e.g. linux-x86_64, macos-arm64, freebsd-x86_64) instead of the\n");
    fprintf(out, "host's, for cross-platform bundling. AE_RELEASE_BASE_URL names a mirror\n");
    fprintf(out, "(docs/package-fetching.md).\n");
}

static void lib_info_usage(FILE* out) {
    fprintf(out,
        "Usage: ae lib-info <path-to-library>\n"
        "\n"
        "Prints the symbol catalog embedded in an `--emit=lib` artifact:\n"
        "  ae build --emit=lib script.ae -o build/script.so\n"
        "  ae lib-info build/script.so\n");
}

/* Prints `cmd`'s usage on stdout. 0 when `cmd` is not a command. */
static int print_command_help(const char* cmd) {
    if (strcmp(cmd, "help") == 0) {
        print_usage();
    } else if (strcmp(cmd, "build") == 0) {
        build_usage(stdout);
    } else if (strcmp(cmd, "add") == 0) {
        add_usage(stdout);
    } else if (strcmp(cmd, "lib-info") == 0) {
        lib_info_usage(stdout);
    } else if (strcmp(cmd, "cflags") == 0) {
        cflags_usage();
    } else if (strcmp(cmd, "lib-path") == 0) {
        lib_path_usage();
    } else if (strcmp(cmd, "fmt") == 0) {
        fmt_usage();
    } else if (strcmp(cmd, "checksec") == 0) {
        ae_checksec_usage();
    } else if (strcmp(cmd, "pad") == 0) {
        ae_pad_usage(stdout);
    } else if (strcmp(cmd, "bindgen") == 0) {
        ae_bindgen_usage(stdout);
    } else if (strcmp(cmd, "toolchain") == 0) {
        ae_toolchain_usage(stdout);
    } else if (strcmp(cmd, "version") == 0) {
        printf("Usage: ae version [<subcommand>]\n");
        printf("  With no subcommand, print this binary's version, the aetherc it runs\n");
        printf("  and any newer release.\n\n");
        ae_version_subcommands(stdout);
    } else if (strcmp(cmd, "init") == 0) {
        printf("Usage: ae init <name>\n");
        printf("  Create a project in the new directory <name>: aether.toml, src/main.ae,\n");
        printf("  tests/, README.md and .gitignore. Fails if <name> already exists.\n");
    } else if (strcmp(cmd, "run") == 0) {
        printf("Usage: ae run [file.ae | dir] [options] [-- program args...]\n");
        printf("  Compile and run a program. With no file, runs the project's src/main.ae.\n");
        printf("  Everything after `--` is passed to the program.\n");
        printf("\nOptions:\n");
        printf("  --extra <file.c>         Compile and link a C file too (repeatable)\n");
        printf("  --lib <dir>              Add to the module search path, after the project's lib/\n");
        printf("                           (repeatable, or %c-separated)\n",
               AETHER_LIB_PATH_SEP_CHAR);
        printf("  --override <dep>=<path>  Use a local checkout for a dependency\n");
        printf("  --shared-runtime         Link against the shared runtime\n");
        printf("  --stack-check            Panic, which try catches, when the stack is nearly used up\n");
        printf("  --null-check             Panic, which try catches, at a field reached through a null\n");
        printf("                           pointer\n");
        printf("  -D NAME                  Declare a build symbol for `when defined(NAME)`\n");
    } else if (strcmp(cmd, "check") == 0) {
        printf("Usage: ae check [file.ae] [-D NAME] [--bce-lines] [--contract-lines]\n");
        printf("  --bce-lines reports bounds checks by source line on stderr.\n");
        printf("  --contract-lines reports which contracts are proven and which are checked\n");
        printf("  at run time, on stderr.\n");
        printf("  Type-check a program without compiling it. With no file, checks the\n");
        printf("  project's src/main.ae.\n");
    } else if (strcmp(cmd, "inspect") == 0) {
        printf("Usage: ae inspect [file.ae]\n");
        printf("  Show what a script declares: imports, capabilities, exports and\n");
        printf("  declarations. With no file, inspects the project's src/main.ae.\n");
    } else if (strcmp(cmd, "test") == 0) {
        printf("Usage: ae test [file.ae | dir]... [--list] [--format=tap|aeocha-v1] [-D NAME]\n");
        printf("  Build and run tests. Every file and directory named runs, in order; a\n");
        printf("  directory runs its tests/ subdirectory when it has one, else itself. With\n");
        printf("  no target, runs tests/. In a directory a test is a file named test_*.ae\n");
        printf("  or *_test.ae (fixtures/ left out). A test passes by exiting 0, and the run\n");
        printf("  fails if any test fails.\n");
        printf("\nOptions:\n");
        printf("  --list               Print the test files that would run, run nothing\n");
        printf("  --format=tap         One aggregated TAP version 13 stream on stdout\n");
        printf("  --format=aeocha-v1   One aeocha v1 block per test file on stdout\n");
        printf("  -D NAME              Declare a build symbol for `when defined(NAME)`\n");
    } else if (strcmp(cmd, "cache") == 0) {
        printf("Usage: ae cache [info|gc|clear|ccid]\n");
        printf("  info   Show the build cache's size, location and limit (the default)\n");
        printf("  gc     Evict least-recently-used builds down to the limit now\n");
        printf("  clear  Remove every cached build\n");
        printf("  ccid   Print the identity of the C compiler a build would use\n");
    } else if (strcmp(cmd, "examples") == 0) {
        printf("Usage: ae examples [dir]\n");
        printf("  Build every example program under dir (default: examples) into build/examples/:\n");
        printf("  a file whose header runs it with `ae run <file>`, or one with no header. A\n");
        printf("  module of another example, or one run another way, is skipped; `make\n");
        printf("  check-examples` runs those.\n");
    } else if (strcmp(cmd, "repl") == 0) {
        printf("Usage: ae repl\n");
        printf("  Start the interactive REPL.\n");
    } else if (strcmp(cmd, "install") == 0) {
        printf("Usage: ae install [<version>]\n");
        printf("  Download and install a release (the latest when no version is given)\n");
        printf("  beside the others in ~/.aether/versions. `ae use <version>` switches to it.\n");
    } else if (strcmp(cmd, "upgrade") == 0 || strcmp(cmd, "update") == 0) {
        printf("Usage: ae %s\n", cmd);
        printf("  Install the latest release and switch to it.\n");
    } else if (strcmp(cmd, "use") == 0) {
        printf("Usage: ae use <version>   (e.g. ae use v0.231.0)\n");
        printf("  Switch to an installed release. `ae version installed` lists them.\n");
    } else {
        return 0;
    }
    return 1;
}

/* True when the command's own arguments ask for help: -h or --help before
 * any `--`. */
static int args_ask_for_help(int argc, char** argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) return 0;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) return 1;
    }
    return 0;
}

static int cmd_run(int argc, char** argv) {
    const char* file = NULL;
    /* 8 KiB, as the extra_sources list merge_toml_extra_sources reads.
     * Needs to fit --extra CLI args plus the full TOML extra_sources
     * concatenated; a list that does not fit is refused. */
    char extra_files[8192] = "";

    /* Index in argv where the program's own arguments begin — everything
     * after a literal `--`. These are forwarded verbatim to the running
     * program (like `cargo run -- args`), so a config-is-code entry point
     * can do `ae run supervisor.ae -- make -j8` and see make/-j8 in its
     * own argv. -1 = no `--` seen, nothing to forward. */
    int prog_args_start = -1;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            prog_args_start = i + 1;  /* rest are the program's args */
            break;                    /* stop flag parsing at the separator */
        } else if (strcmp(argv[i], "--extra") == 0 && i + 1 < argc) {
            if (!extras_append(extra_files, sizeof(extra_files), argv[++i])) {
                fprintf(stderr, "Error: too many --extra files (the list exceeds 8 KiB)\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--shared-runtime") == 0) {
            /* #2297: link against the shared runtime. */
            g_shared_runtime = true;
        } else if (strcmp(argv[i], "--stack-check") == 0) {
            g_stack_check = true;
        } else if (strcmp(argv[i], "--null-check") == 0) {
            g_null_check = true;
        } else if (strcmp(argv[i], "--override") == 0 && i + 1 < argc) {
            /* #1901 part 2: --override <dep>=<path>, Bazel's
             * --override_repository shape. Leaves no trace in the manifest,
             * which is what "just this once" and "CI proving an unpublished
             * branch" want. The resolver announces every override it applies. */
            ae_dep_override_append(argv[++i]);
        } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            /* Issue #413: each `--lib X` appends to the lib search
             * path with the platform separator. A single value may
             * itself be a separator-string (`a:b` POSIX / `a;b`
             * Win); the aetherc side splits before resolving.
             * Repeated flags and separator strings compose. */
            tc_lib_dir_append(argv[++i]);
        } else if (strncmp(argv[i], "-D", 2) == 0) {
            /* Build symbols, the same flag `ae build` takes. Before this,
             * `ae run -D X file.ae` took X for the file and `-DX` was
             * skipped without a word. */
            if (ae_define_arg(argc, argv, &i) < 0) return 1;
        } else if (argv[i][0] != '-' && !file) {
            file = argv[i];
        }
    }

    /* #3181: compile from the project root, as `ae build` does: a directory
     * named on the command line is the project (its src/main.ae is the
     * program), and otherwise an ancestor's aether.toml makes its directory
     * the root. Imports then resolve against the project's lib/ and src/,
     * and its manifest gives the dependencies, defines and extra sources,
     * whichever directory the command was typed in. Entering is a chdir;
     * the paths typed relative to where the user stands move with it, and
     * leave_project() goes back before the program starts, so the program
     * runs where the command was typed (#2148). Before this the compile ran
     * in the caller's directory: `ae run app/` and `ae run` from app/src
     * could not import a module from app/lib. */
    if (file && dir_exists(file)) {
        const char* named = file;
        char* probe = ae_path_printf("%s/src/main.ae", named);
        int has_main = path_exists(probe);
        free(probe);
        if (!has_main) {
            char* toml_path = ae_path_printf("%s/aether.toml", named);
            if (path_exists(toml_path))
                fprintf(stderr, "Error: No src/main.ae found in %s\n", named);
            else
                fprintf(stderr, "Error: '%s' is not an Aether project directory\n", named);
            free(toml_path);
            return 1;
        }
        if (enter_named_project(named) < 0) return 1;
        file = "src/main.ae";
    } else {
        find_and_chdir_to_aether_toml(&file);
    }
    if (g_entered_from[0]) {
        if (extra_files[0]) {
            char rebased[8192] = "";
            const char* cursor = extra_files;
            char tok[2048];
            while (extras_next(&cursor, tok, sizeof(tok)))
                extras_append(rebased, sizeof(rebased), walkup_rebase(tok));
            snprintf(extra_files, sizeof(extra_files), "%s", rebased);
        }
        rebase_typed_lib_dirs();
    }

    /* #1901: [dependencies] join the module search path, after the caller's
     * own --lib flags so an explicit path still wins. Read from the project
     * root, entered above. */
    if (ae_resolve_dependencies() < 0) return 1;
    load_defines_from_toml();
    /* #3842: the C compiler's `--version`, part of the cache key, runs from
     * here while ae resolves the program and walks its trees. */
    cache_ccid_start();

    // Project mode: no file argument, the project's src/main.ae
    if (!file && path_exists("aether.toml")) {
        if (path_exists("src/main.ae"))
            file = "src/main.ae";
        else {
            fprintf(stderr, "Error: aether.toml found but src/main.ae is missing.\n");
            fprintf(stderr, "Create src/main.ae or specify a file: ae run <file.ae>\n");
            return 1;
        }
    }

    if (!file) {
        fprintf(stderr, "Error: No input file specified.\n");
        fprintf(stderr, "Usage: ae run <file.ae>\n");
        fprintf(stderr, "   or: Create a project with 'ae init <name>'\n");
        return 1;
    }

    if (!path_exists(file)) {
        fprintf(stderr, "Error: File not found: %s\n", file);
        return 1;
    }

    char c_file[2048], exe_file[2048], cmd[AE_CMD_BUF];

    // Merge toml [[bin]] extra_sources into extra_files BEFORE the cache
    // check. Otherwise editing an FFI shim listed in aether.toml wouldn't
    // invalidate the cached exe (extras content is part of the cache key).
    if (!merge_toml_extra_sources(file, extra_files, sizeof(extra_files))) return 1;

    // Binary-import prepass: synthesize interface stubs for any
    // `import foo` that resolves to a precompiled libfoo.so, and record
    // it on the link line. No-op for all-source programs. Before the cache
    // check (#2297): the libraries it finds, and whether one of them links
    // the shared runtime, are part of the cache key.
    if (!prepare_binary_imports(file)) return 1;

    // --- Cache check ---
    // ae run uses -O0 (fast dev builds). Check if we have a cached exe for
    // this exact source + compiler + extras combination.
    bool using_cache = false;
    char cached_exe[1024] = "";
    /* One salt for the lookup and the publish key below (#2500); it lives
     * for the process. */
    const char* run_key_salt = ae_define_salt(run_mode_salt());
    /* #3599: as `ae build` does, no lookup (and no tree walk) for a source
     * with no depfile yet: nothing is published under the key it would make.
     * aetherc writes the depfile, and the key it gives below is published. */
    unsigned long long cache_key = 0;
    if (!cache_lookup_can_hit(file)) {
        if (tc.verbose) fprintf(stderr, "[cache] miss: no depfile yet, nothing to look up\n");
    } else {
        cache_key = compute_cache_key(file, extra_files, "O0", run_key_salt);
    }
    if (cache_key != 0) {
        init_cache_dir();
        snprintf(cached_exe, sizeof(cached_exe), "%s/%016llx" EXE_EXT, s_cache_dir, cache_key);
        if (path_exists(cached_exe)) {
            if (tc.verbose) fprintf(stderr, "[cache] hit: %016llx\n", cache_key);
            cache_touch(cached_exe);   /* least-recently-USED, for the cap */
            cache_touch_depfile(file); /* and its depfile, for the 30-day sweep */
            leave_project_keeping(cached_exe, sizeof(cached_exe));
            char** run_argv = build_run_argv(cached_exe, argc, argv, prog_args_start);
            if (!run_argv) {
                fprintf(stderr, "Error: out of memory\n");
                return 1;
            }
            ae_windows_dll_path_for_run();
            int rc = run_argv_forwarding(run_argv);
            free(run_argv);
            /* A program that never started has said why; it did not crash. */
            if (rc == AE_SPAWN_FAILED) return 1;
            if (rc < 0) report_crash(rc);
            return rc;
        }
        if (tc.verbose) fprintf(stderr, "[cache] miss: %016llx\n", cache_key);
        using_cache = true;
        /* #1882: on this (cold) build, have aetherc write the dependency
         * manifest, which goes to the source's stable depfile slot, so the
         * next run keys on exact deps rather than the conservative tree
         * walk. */
        cache_manifest_begin(file, g_emit_deps_path, sizeof(g_emit_deps_path));
    } else {
        /* #2538: no key, because a tree walk could not see every file, or
         * because the last build's module flags no longer resolve (a package
         * removed since, with the module that asked for it). The manifest
         * needs neither, so ask for it anyway; the key recomputed from it
         * below is one this build can publish under. */
        cache_manifest_begin(file, g_emit_deps_path, sizeof(g_emit_deps_path));
    }

    // Determine temp .c file path and exe path
    // If caching: write exe directly to cache slot (no extra copy needed)
    // Outside the tree, the C and an uncached exe go into this process's
    // private temp directory (#3745): a pid in a name in the shared temp
    // directory stopped neither a symlink planted there nor a file another
    // user rewrote between the write and the compile.
    int pid = (int)getpid();
    if (tc.dev_mode) {
        snprintf(c_file, sizeof(c_file), "%s/build/_ae_%d.c", tc.root, pid);
    } else if (!ae_private_temp_path(c_file, sizeof(c_file), "run.c")) {
        return 1;
    }
    if (using_cache) {
        // Link into a private temp beside the slot, publish by rename
        // after a successful build (#1032) — never let ld write the
        // final slot in place, or a concurrent hit execs a partial exe.
        snprintf(exe_file, sizeof(exe_file), "%s.tmp.%d", cached_exe, pid);
    } else if (tc.dev_mode) {
        snprintf(exe_file, sizeof(exe_file), "%s/build/_ae_%d" EXE_EXT, tc.root, pid);
    } else if (!ae_private_temp_path(exe_file, sizeof(exe_file), "run" EXE_EXT)) {
        return 1;
    }

    // (The binary-import prepass ran before the cache check: see there.)

    // Host-bridge prepass: `import contrib.host.<lang>` queues
    // libaether_host_<lang>.a onto the link line. Import-driven so a
    // pure-Aether program doesn't gain libtcl et al. as runtime
    // dependencies it doesn't use.
    if (!prepare_host_bridge_imports(file)) return 1;

    // Step 1: Compile .ae to .c
    if (tc.verbose) printf("Compiling %s...\n", file);
    build_aetherc_cmd(cmd, sizeof(cmd), file, c_file);

    // Show compiler warnings (stderr), hide the normal stdout chatter — the
    // aetherc step can emit warnings (e.g. #1780 self-shadowing import) that a
    // plain `ae run` must not swallow. Mirrors the gcc step below, which already
    // uses run_cmd_show_warnings. (run_cmd_quiet dropped stderr, hiding them.)
    char clog[1024];
    compile_log_path(clog, sizeof(clog));
    int aetherc_ret = tc.verbose ? run_cmd(cmd) : run_cmd_capture_stdout(cmd, clog);
    if (aetherc_ret != 0) {
        char note[AE_EXIT_NOTE_MAX];
        exit_status_note(note, sizeof(note), aetherc_ret);
        if (!tc.verbose) dump_captured_stdout(clog);
        remove(clog);
        fprintf(stderr, "Compilation failed.%s\n", note);
        ae_report_newer_release(stderr);
        return 1;
    }
    remove(clog);

    /* #1882: aetherc has now written the depfile, so recompute the cache key —
     * this time compute_cache_key folds the exact deps and yields the SAME key
     * the next run will compute. Publish the artifact under THAT key, not the
     * cold tree-walk key, or every warm run would miss (the artifact would sit
     * under a key nobody computes again). A build that had no key (an
     * incomplete walk, #2538) starts caching here when the depfile gives it
     * one. With no key now, nothing is stored: the lookup's key may come from
     * the dependencies of another build of this source, and an entry under it
     * outlives an edit to a module of this one (#4269). */
    cache_note_module_flags(c_file);
    if (g_emit_deps_path[0]) {
        /* The same salt as the lookup (#2500): a bare "run" here dropped the
         * binary-import part, so a program with one published under a key
         * its next run never computes. */
        cache_key = cache_store_key(file, extra_files, "O0", run_key_salt);
        using_cache = cache_key != 0;
        if (using_cache) {
            init_cache_dir();
            snprintf(cached_exe, sizeof(cached_exe), "%s/%016llx" EXE_EXT, s_cache_dir, cache_key);
            snprintf(exe_file, sizeof(exe_file), "%s.tmp.%d", cached_exe, (int)getpid());
        }
    }

    // Step 2: Compile .c to executable with runtime (-O0 for fast dev builds).
    // toml [[bin]] extra_sources were already merged into extra_files above
    // (before the cache check), so no further reading is needed here.
    const char* run_extra = extra_files[0] ? extra_files : NULL;
    if (!require_entry_point(c_file, file)) {
        remove(c_file);
        return 1;
    }
    build_gcc_cmd(cmd, sizeof(cmd), c_file, exe_file, false, run_extra);
    // Show stderr (gcc warnings like -Wformat) even in non-verbose mode
    char glog[1024];
    compile_log_path(glog, sizeof(glog));
    int gcc_ret = tc.verbose ? run_cmd(cmd) : run_cmd_capture_stdout(cmd, glog);
    if (gcc_ret != 0) {
        char note[AE_EXIT_NOTE_MAX];
        exit_status_note(note, sizeof(note), gcc_ret);
        if (!tc.verbose) dump_captured_stdout(glog);
        remove(glog);
        fprintf(stderr, "Build failed.%s\n", note);
        hint_extra_beside_module_sources(c_file, run_extra);
        remove(c_file);
        remove(exe_file);  // partial link output, if any
        remove_dsym_bundle(exe_file);
        return 1;
    }
    remove(glog);

    if (!cache_store_key_holds(cache_key, file, extra_files, "O0", run_key_salt))
        using_cache = false;

    // Clean up temp .c file (exe stays in cache if caching, else clean up too)
    remove(c_file);
    // macOS: drop the dsymutil bundle the -g link left beside the temp
    // exe — cache slots don't carry debug bundles, and the rename below
    // moves only the exe (#1032).
    remove_dsym_bundle(exe_file);

    // Publish the freshly-linked exe into its cache slot (#1032). The
    // rename is atomic, so concurrent invocations see the old complete
    // file, the new complete file, or a miss — never a partial slot.
    if (using_cache) {
        if (cache_publish(exe_file, cached_exe) == 0) {
            strncpy(exe_file, cached_exe, sizeof(exe_file) - 1);
            exe_file[sizeof(exe_file) - 1] = '\0';
            cache_note_published();
            cache_enforce_limit(cached_exe, 0);
        } else {
            // Exotic-filesystem rename failure: run the private temp
            // exe and clean it up like an uncached build.
            if (tc.verbose) fprintf(stderr, "[cache] publish failed for %016llx\n", cache_key);
            using_cache = false;
        }
    }

    // Step 3: run it, forwarding any post-`--` args (see build_run_argv).
    leave_project_keeping(exe_file, sizeof(exe_file));
    char** run_argv = build_run_argv(exe_file, argc, argv, prog_args_start);
    if (!run_argv) {
        fprintf(stderr, "Error: out of memory\n");
        remove(exe_file);
        return 1;
    }
    ae_windows_dll_path_for_run();
    int rc = run_argv_forwarding(run_argv);
    free(run_argv);

    if (rc < 0) {
        /* A program that never started has said why; it did not crash. */
        if (rc != AE_SPAWN_FAILED) report_crash(rc);
        // Remove a crashed or unstartable binary from the cache so the next
        // run recompiles
        if (using_cache) remove(exe_file);
    }

    // If not cached, remove the temp exe
    if (!using_cache) remove(exe_file);

    return rc == AE_SPAWN_FAILED ? 1 : rc;
}

static int cmd_check(int argc, char** argv) {
    const char* file = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--bce-lines") == 0) {
            g_bce_lines = true;
        } else if (strcmp(argv[i], "--contract-lines") == 0) {
            g_contract_lines = true;
        } else if (strncmp(argv[i], "-D", 2) == 0) {
            if (ae_define_arg(argc, argv, &i) < 0) return 1;
        } else if (argv[i][0] != '-') {
            file = argv[i];
        }
    }
    /* #3181: checked from the project root, as `ae build` builds, so an
     * import of the project's lib/ resolves from any of its directories.
     * Nothing runs, so the check need not go back. */
    find_and_chdir_to_aether_toml(&file);
    rebase_typed_lib_dirs();
    /* [dependencies] and [patch] join the search path as for `ae build` and
     * `ae run`: without them a project that built and ran clean failed its
     * check with the dependency's import unresolved. After the walk-up, so
     * the manifest is read from the project root. */
    if (ae_resolve_dependencies() < 0) return 1;
    load_defines_from_toml();

    // Project mode
    static char project_main[1200];
    if (!file && path_exists(ae_manifest_path())) {
        if (path_exists(manifest_relative("src/main.ae", project_main, sizeof(project_main))))
            file = manifest_relative("src/main.ae", project_main, sizeof(project_main));
        else {
            fprintf(stderr, "Error: aether.toml found but src/main.ae is missing.\n");
            return 1;
        }
    }

    if (!file) {
        fprintf(stderr, "Usage: ae check [--bce-lines] [--contract-lines] <file.ae>\n");
        return 1;
    }

    if (!path_exists(file)) {
        fprintf(stderr, "Error: File not found: %s\n", file);
        return 1;
    }

    /* A binary import resolves to the stub its library's catalog gives, as
     * for `ae build` and `ae run` (#3013): without it the check refused the
     * import as unresolved. */
    if (!prepare_binary_imports(file)) return 1;
    /* Named as such, as a build names them (#4112): what a stub declares of
     * a type the program has not got is settled only there. */
    char* stub_flags = ae_binimport_stub_flags();

    /* Build the same `--lib X --lib Y …` flag sequence the compile
     * path uses (cc_command_build); one flag per entry sidesteps
     * shell quoting on cmd.exe + MSYS2. Issue #413. */
    char* lib_flags = tc_lib_flags();
    char* cmd = ae_strdup_printf("\"%s\"%s%s --check%s%s \"%s\"",
                                 tc.compiler, defines_flags(), lib_flags,
                                 stub_flags, report_flags(), file);
    free(lib_flags);
    free(stub_flags);
    if (!cmd) {
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        return 1;
    }
    int rc = run_cmd(cmd);
    free(cmd);
    return rc;
}

// `ae inspect <file.ae>` — operator-facing summary of what a script
// declares (imports, capability posture, exports/entry, declarations).
// Delegates to `aetherc --emit=inspect`, which walks the post-typecheck
// AST and prints to stdout; no .c is written. Issue #473.
static int cmd_inspect(int argc, char** argv) {
    const char* file = NULL;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] != '-') file = argv[i];
    }

    // Project mode: default to the manifest's src/main.ae when run inside a project.
    static char project_main[1200];
    if (!file && path_exists(ae_manifest_path())) {
        if (path_exists(manifest_relative("src/main.ae", project_main, sizeof(project_main)))) {
            file = manifest_relative("src/main.ae", project_main, sizeof(project_main));
        } else {
            fprintf(stderr, "Error: aether.toml found but src/main.ae is missing.\n");
            return 1;
        }
    }
    if (!file) {
        fprintf(stderr, "Usage: ae inspect <file.ae>\n");
        return 1;
    }
    if (!path_exists(file)) {
        fprintf(stderr, "Error: File not found: %s\n", file);
        return 1;
    }

    /* One `--lib X` per entry, same as cmd_check — keeps import
     * resolution consistent so the reported imports resolve the way a
     * build would. Issue #413. A compiled package's resolves to its stub
     * (#4112), as cmd_check's does. */
    if (!prepare_binary_imports(file)) return 1;
    char* stub_flags = ae_binimport_stub_flags();
    char* lib_flags = tc_lib_flags();
    char* cmd = ae_strdup_printf("\"%s\" --emit=inspect%s%s \"%s\"",
                                 tc.compiler, lib_flags, stub_flags, file);
    free(lib_flags);
    free(stub_flags);
    if (!cmd) {
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        return 1;
    }
    int rc = run_cmd(cmd);
    free(cmd);
    return rc;
}

// Forward declaration — cmd_build_namespace delegates to cmd_build for the
// actual link step, but cmd_build is defined further down.
static int cmd_build(int argc, char** argv);

// =============================================================================
// Per-language SDK generation for `ae build --namespace`
//
// After the namespace .so is built, this layer reads the manifest JSON
// and the function list (both via aetherc) and emits one host-language
// SDK per binding target the manifest declared. v1: Python only; Java
// follows in a separate chunk.
//
// The generated SDKs all use the same shape so the user experience is
// consistent across languages:
//   - construct an instance pointing at the .so
//   - set_<input>(value) per input
//   - on_<event>(callback) per event
//   - <function>(args...) per script function
//   - describe() returns the manifest
// =============================================================================

/* Captured manifest fields used during SDK generation. Mirrors the JSON
 * shape; only the fields the generators need. Every string whole on the
 * heap ("" when absent) and the inputs and events as many as the JSON has
 * (#2888: 128-byte names were cut, and past 64 entries the rest dropped;
 * aetherc refuses a namespace aether_describe() cannot hold). Freed with
 * captured_manifest_free. */
typedef struct {
    char* name;
    char* type;
} CapturedInput;

typedef struct {
    char* name;
    char* carries;
} CapturedEvent;

typedef struct {
    char* ns_name;
    char* py_module;
    char* rb_module;
    char* java_pkg;
    char* java_class;
    int  input_count;
    CapturedInput* inputs;
    int  event_count;
    CapturedEvent* events;
} CapturedManifest;

/* A function of the namespace, from `--list-functions`: its name, return
 * type and parameters, each string whole and the parameters as many as it
 * has (#2888: a 128-byte name or a 64-byte type was cut, past 16 parameters
 * the rest were dropped, past 64 functions the rest too, and the bindings
 * then named what the library does not export). Heap strings, freed with
 * captured_functions_free. */
typedef struct {
    char* name;
    char* type;
} CapturedParam;

typedef struct {
    char* name;
    char* ret;
    int  param_count;
    CapturedParam* params;
} CapturedFunction;

int aetherc_capture_stdout_whole(const char* arg1, const char* in_path,
                                        const char* arg2_or_null, char** out);

/* Run aetherc with the given args and capture stdout into out_buf. Output
 * that does not fit is reported and the capture fails (#2888): cut, the
 * caller parsed what happened to fit. */
int aetherc_capture_stdout(const char* arg1, const char* in_path,
                                  const char* arg2_or_null,
                                  char* out_buf, size_t out_size) {
    char* whole = NULL;
    int rc = aetherc_capture_stdout_whole(arg1, in_path, arg2_or_null, &whole);
    size_t n = strlen(whole);
    if (n >= out_size) {
        fprintf(stderr, "Error: aetherc %s printed %zu bytes; at most %zu are read here\n",
                arg1, n, out_size - 1);
        out_buf[0] = '\0';
        free(whole);
        return rc ? rc : 1;
    }
    memcpy(out_buf, whole, n + 1);
    free(whole);
    return rc;
}

/* aetherc_capture_stdout into a heap string of any length, for free(). */
int aetherc_capture_stdout_whole(const char* arg1, const char* in_path,
                                        const char* arg2_or_null, char** out) {
    *out = ae_path_printf("%s", "");
    char* cmd;
    /* Forward the same `--lib` search path the real compile uses, so an
     * inspect/manifest prepass resolves bare-name `--lib`-backed imports
     * instead of falsely reporting them unresolved. See tc_lib_flags. */
    char* lib_flags = tc_lib_flags();
    if (arg2_or_null) {
        cmd = ae_strdup_printf("\"%s\" %s%s \"%s\" \"%s\"",
                               tc.compiler, arg1, lib_flags, in_path, arg2_or_null);
    } else {
        /* The output path aetherc must be given but will not write: the
         * platform's null device. A literal /dev/null on Windows is a file
         * aetherc cannot open ("Error opening output file: Invalid
         * argument"), which is how `ae build --namespace` failed there. */
#ifdef _WIN32
        const char* devnull = "NUL";
#else
        const char* devnull = "/dev/null";
#endif
        cmd = ae_strdup_printf("\"%s\" %s%s \"%s\" %s",
                               tc.compiler, arg1, lib_flags, in_path, devnull);
    }
    free(lib_flags);
    if (!cmd) {
        fprintf(stderr, "Error: out of memory building the compiler command.\n");
        return 1;
    }
    /* Through the same runner every other aetherc invocation uses, with the
     * output captured to a file. popen() on Windows hands the line to
     * cmd.exe, whose rule for a command line that starts with a quote strips
     * the first and last quote of the whole line, so
     *   "D:\..\aetherc.exe" --emit-namespace-manifest "./manifest.ae" NUL
     * became `D:\..\aetherc.exe" --emit-namespace-manifest "./manifest.ae`
     * — "El sistema no puede encontrar la ruta especificada", and every
     * `ae build --namespace` on Windows fell back to a library named after
     * the directory. run_command tokenises and spawns directly. */
    char capture[1024];
    compile_log_path(capture, sizeof(capture));
    int rc = run_cmd_capture_stdout(cmd, capture);
    free(cmd);
    /* Text mode, as popen("r") was: aetherc's stdout carries "\r\n" on
     * Windows, and a '\r' left on the last token of a line ("string\r")
     * fails every type lookup the namespace SDK generators do. Read whole,
     * a chunk at a time. */
    FILE* p = fopen(capture, "r");
    if (p) {
        char chunk[4096];
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), p)) > 0)
            ae_path_appendf(out, "%.*s", (int)got, chunk);
        fclose(p);
    }
    remove(capture);
    return rc;
}

static char* sdk_buffer(size_t cap);

/* Tiny ad-hoc JSON-ish field extractor. The aetherc JSON format is
 * stable and one-line-per-array-element, so simple substring + scanf
 * is sufficient: we don't pull in a real JSON parser. Returns the
 * unescaped string content (no quotes), whole, as a heap string for
 * free(): "" when the field is missing or null. */

static char* json_string_field(const char* json, const char* key) {
    /* Look for `"key":` (the keys are this file's own short literals) */
    char needle[160];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    const char* p = strstr(json, needle);
    char* out = NULL;
    if (p) {
        p += strlen(needle);
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '"') {
            p++;
            /* The value whole (#2888): its length first, then the copy. */
            size_t n = 0;
            for (const char* q = p; *q && *q != '"'; q += (*q == '\\' && q[1]) ? 2 : 1) n++;
            out = sdk_buffer(n + 1);
            size_t i = 0;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) {
                    char c = p[1];
                    out[i++] = c == 'n' ? '\n' : c == 't' ? '\t' : c;
                    p += 2;
                } else {
                    out[i++] = *p++;
                }
            }
            out[i] = '\0';
        }
    }
    return out ? out : ae_path_printf("%s", "");
}

static void captured_manifest_free(CapturedManifest* m) {
    free(m->ns_name);
    free(m->py_module);
    free(m->rb_module);
    free(m->java_pkg);
    free(m->java_class);
    for (int i = 0; i < m->input_count; i++) {
        free(m->inputs[i].name);
        free(m->inputs[i].type);
    }
    free(m->inputs);
    for (int i = 0; i < m->event_count; i++) {
        free(m->events[i].name);
        free(m->events[i].carries);
    }
    free(m->events);
    memset(m, 0, sizeof(*m));
}

static void* ae_grow_array(void* arr, int count, int* cap, size_t size);

/* Parse the manifest JSON produced by aetherc --emit-namespace-manifest.
 * Returns 0 on success, -1 on failure; either way the caller frees `m`
 * with captured_manifest_free. */
static int parse_manifest_json(const char* json, CapturedManifest* m) {
    memset(m, 0, sizeof(*m));
    m->ns_name = json_string_field(json, "namespace");

    /* Bindings live under "bindings": { "java": { "package":, "class": },
     * "python": { "module": }, "go": { "package": } }. Scope each
     * sub-object before extracting so we don't grab the wrong "package"
     * (java's vs go's). */
    const char* java_obj   = strstr(json, "\"java\":");
    const char* python_obj = strstr(json, "\"python\":");
    const char* ruby_obj   = strstr(json, "\"ruby\":");
    const char* go_obj     = strstr(json, "\"go\":");
    m->java_pkg   = java_obj   ? json_string_field(java_obj, "package") : ae_path_printf("%s", "");
    m->java_class = java_obj   ? json_string_field(java_obj, "class")   : ae_path_printf("%s", "");
    m->py_module  = python_obj ? json_string_field(python_obj, "module") : ae_path_printf("%s", "");
    m->rb_module  = ruby_obj   ? json_string_field(ruby_obj, "module")  : ae_path_printf("%s", "");
    /* Go binding stored but unused for now — emitter is a stub. */
    (void)go_obj;

    /* Inputs and events: each occurrence of `"name":` inside an array
     * element marks a new entry. We scan linearly to keep declaration
     * order. The JSON is one entry per pair like
     *   {"name": "X", "type": "Y"} or {"name": "X", "carries": "Y"}.
     */
    const char* inputs_start = strstr(json, "\"inputs\":");
    const char* events_start = strstr(json, "\"events\":");
    const char* bindings_start = strstr(json, "\"bindings\":");
    if (!inputs_start || !events_start || !bindings_start) return -1;

    /* Walk inputs. */
    const char* p = inputs_start;
    int cap = 0;
    while ((p = strstr(p, "{\"name\":")) && p < events_start) {
        m->inputs = ae_grow_array(m->inputs, m->input_count, &cap, sizeof(*m->inputs));
        m->inputs[m->input_count].name = json_string_field(p, "name");
        m->inputs[m->input_count].type = json_string_field(p, "type");
        m->input_count++;
        p++;
    }
    /* Walk events. */
    p = events_start;
    cap = 0;
    while ((p = strstr(p, "{\"name\":")) && p < bindings_start) {
        m->events = ae_grow_array(m->events, m->event_count, &cap, sizeof(*m->events));
        m->events[m->event_count].name = json_string_field(p, "name");
        m->events[m->event_count].carries = json_string_field(p, "carries");
        m->event_count++;
        p++;
    }
    return 0;
}

/* `arr`, `count` elements of `size` bytes in `*cap` slots, with a slot for
 * one more: grown as needed, out of memory ending the run. */
static void* ae_grow_array(void* arr, int count, int* cap, size_t size) {
    if (count < *cap) return arr;
    int ncap = *cap ? *cap * 2 : 8;
    void* grown = realloc(arr, (size_t)ncap * size);
    if (!grown) {
        fprintf(stderr, "Error: out of memory reading the namespace's function list\n");
        exit(1);
    }
    *cap = ncap;
    return grown;
}

static void captured_functions_free(CapturedFunction* fns, int n) {
    for (int i = 0; i < n; i++) {
        free(fns[i].name);
        free(fns[i].ret);
        for (int p = 0; p < fns[i].param_count; p++) {
            free(fns[i].params[p].name);
            free(fns[i].params[p].type);
        }
        free(fns[i].params);
    }
    free(fns);
}

/* Parse the function list `name|return|p1:t1,p2:t2,...` (one per line,
 * the last one with or without its newline) into `*out`, a heap array for
 * captured_functions_free. Returns the number of functions. Every line,
 * name, type and parameter is taken whole, however many there are (#2888). */
static int parse_function_list(const char* text, CapturedFunction** out) {
    CapturedFunction* fns = NULL;
    int count = 0, cap = 0;
    const char* p = text;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        char* line = ae_path_printf("%.*s", (int)line_len, p);
        p = eol ? eol + 1 : p + line_len;

        char* bar1 = strchr(line, '|');
        char* bar2 = bar1 ? strchr(bar1 + 1, '|') : NULL;
        if (!bar2) { free(line); continue; }
        *bar1 = '\0';
        *bar2 = '\0';

        fns = ae_grow_array(fns, count, &cap, sizeof(*fns));
        CapturedFunction* f = &fns[count++];
        memset(f, 0, sizeof(*f));
        f->name = ae_path_printf("%s", line);
        f->ret = ae_path_printf("%s", bar1 + 1);

        /* params: comma-separated name:type */
        int pcap = 0;
        char* piece = bar2 + 1;
        while (*piece) {
            char* comma = strchr(piece, ',');
            if (comma) *comma = '\0';
            char* colon = strchr(piece, ':');
            if (colon) {
                *colon = '\0';
                f->params = ae_grow_array(f->params, f->param_count, &pcap, sizeof(*f->params));
                f->params[f->param_count].name = ae_path_printf("%s", piece);
                f->params[f->param_count].type = ae_path_printf("%s", colon + 1);
                f->param_count++;
            }
            if (!comma) break;
            piece = comma + 1;
        }
        free(line);
    }
    *out = fns;
    return count;
}

/* Skip functions the user marked or the pipeline synthesized:
 *   - main() is the synthesized empty entry
 *   - setup() is the manifest-builder entry from manifest.ae (we don't
 *     want to expose it as part of the namespace SDK) */
static int is_skipped_function(const char* name) {
    return strcmp(name, "main") == 0 || strcmp(name, "setup") == 0;
}

/* Map an Aether type spelling to a Python ctypes type name. Returns
 * NULL if the type isn't representable in v1 — caller should skip the
 * function with a warning. */
static const char* py_ctype_for(const char* aether_type) {
    if (strcmp(aether_type, "int")    == 0) return "ctypes.c_int32";
    if (strcmp(aether_type, "long")   == 0) return "ctypes.c_int64";
    if (strcmp(aether_type, "ulong")  == 0) return "ctypes.c_uint64";
    if (strcmp(aether_type, "float")  == 0) return "ctypes.c_float";
    if (strcmp(aether_type, "bool")   == 0) return "ctypes.c_int32";
    if (strcmp(aether_type, "string") == 0) return "ctypes.c_char_p";
    if (strcmp(aether_type, "ptr")    == 0) return "ctypes.c_void_p";
    if (strcmp(aether_type, "void")   == 0) return "None";
    return NULL;
}

/* Map an Aether type to a Ruby Fiddle type constant. Returns NULL for
 * types not representable in v1 (caller should skip the function with
 * a warning, same convention as Python and Java). */
static const char* rb_fiddle_type_for(const char* aether_type) {
    if (strcmp(aether_type, "int")    == 0) return "Fiddle::TYPE_INT";
    if (strcmp(aether_type, "long")   == 0) return "Fiddle::TYPE_LONG_LONG";
    if (strcmp(aether_type, "ulong")  == 0) return "Fiddle::TYPE_LONG_LONG";  /* unsigned view */
    if (strcmp(aether_type, "float")  == 0) return "Fiddle::TYPE_FLOAT";
    if (strcmp(aether_type, "bool")   == 0) return "Fiddle::TYPE_INT";
    if (strcmp(aether_type, "string") == 0) return "Fiddle::TYPE_VOIDP";  /* C string ptr */
    if (strcmp(aether_type, "ptr")    == 0) return "Fiddle::TYPE_VOIDP";
    if (strcmp(aether_type, "void")   == 0) return "Fiddle::TYPE_VOID";
    return NULL;
}

/* Convert snake_case to CamelCase for class / event method names. */
static void to_camel(const char* in, char* out, size_t out_size) {
    size_t i = 0;
    int next_upper = 1;
    for (const char* p = in; *p && i + 1 < out_size; p++) {
        if (*p == '_') { next_upper = 1; continue; }
        out[i++] = next_upper ? (char)toupper((unsigned char)*p) : *p;
        next_upper = 0;
    }
    out[i] = '\0';
}

/* Convert PascalCase or camelCase to snake_case for Ruby method names.
 * Inserts '_' before each uppercase that follows a lowercase or digit.
 *   "OrderPlaced"   -> "order_placed"
 *   "TradeKilled"   -> "trade_killed"
 *   "HTTPResponse"  -> "http_response" (best-effort; consecutive caps
 *                                       collapse into a single run). */
static void to_snake(const char* in, char* out, size_t out_size) {
    size_t i = 0;
    for (const char* p = in; *p && i + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (p > in && isupper(c)) {
            unsigned char prev = (unsigned char)*(p - 1);
            unsigned char next = (unsigned char)*(p + 1);
            int prev_lower = islower(prev) || isdigit(prev);
            int next_lower = next && islower(next);
            if ((prev_lower || next_lower) && i + 1 < out_size) {
                out[i++] = '_';
            }
        }
        if (i + 1 < out_size) out[i++] = (char)tolower(c);
    }
    out[i] = '\0';
}

/* A heap buffer of `cap` bytes, out of memory ending the run. */
static char* sdk_buffer(size_t cap) {
    char* out = malloc(cap);
    if (!out) {
        fprintf(stderr, "Error: out of memory writing the namespace SDK\n");
        exit(1);
    }
    return out;
}

/* to_camel and to_snake into heap strings sized for the longest result, for
 * free() (#2888: 128 and 160 bytes cut a long name). CamelCase drops the
 * underscores, so it is never longer than its input; snake_case adds at
 * most one '_' before each character. */
static char* camel_of(const char* in) {
    size_t cap = strlen(in) + 1;
    char* out = sdk_buffer(cap);
    to_camel(in, out, cap);
    return out;
}

static char* snake_of(const char* in) {
    size_t cap = 2 * strlen(in) + 1;
    char* out = sdk_buffer(cap);
    to_snake(in, out, cap);
    return out;
}

/* Generate the Python SDK file for a namespace. Single self-contained
 * .py module — no imports beyond stdlib (ctypes, pathlib). */
static int emit_python_sdk(const CapturedManifest* m,
                           const CapturedFunction* fns, int fn_count,
                           const char* lib_path,
                           const char* out_dir,
                           const char* str_release) {
    if (!m->py_module[0]) return 0;  /* no python binding declared */

    char* out_path = ae_path_printf("%s/%s.py", out_dir, m->py_module);
    FILE* f = fopen(out_path, "w");
    if (!f) {
        fprintf(stderr, "Error: cannot write %s\n", out_path);
        free(out_path);
        return -1;
    }

    /* Convert namespace name to a Python class name (snake_case → CamelCase). */
    char* cls = camel_of(m->ns_name);

    fprintf(f,
"\"\"\"Auto-generated Aether namespace binding for `%s`.\n"
"\n"
"Do not edit by hand, regenerated by `ae build --namespace`.\n"
"\n"
"Usage:\n"
"    from %s import %s\n"
"    ns = %s()\n"
"    ns.on_<event>(lambda id: ...)\n"
"    ns.set_<input>(value)\n"
"    result = ns.<function>(args)\n"
"\"\"\"\n"
"import ctypes\n"
"import pathlib\n"
"from typing import Callable, List, Optional\n"
"\n",
        m->ns_name, m->py_module, cls, cls);

    /* Manifest mirror types — small dataclasses populated by walking the
     * AetherNamespaceManifest struct returned by aether_describe(). The
     * struct layout MUST match runtime/aether_host.h. */
    fprintf(f,
"# --- Discovery: mirror of AetherNamespaceManifest in runtime/aether_host.h.\n"
"# Layout MUST stay in sync with the C struct, change both at once.\n"
"\n"
"class _InputDecl(ctypes.Structure):\n"
"    _fields_ = [(\"name\", ctypes.c_char_p),\n"
"                (\"type_signature\", ctypes.c_char_p)]\n"
"\n"
"class _EventDecl(ctypes.Structure):\n"
"    _fields_ = [(\"name\", ctypes.c_char_p),\n"
"                (\"carries_type\", ctypes.c_char_p)]\n"
"\n"
"class _JavaBinding(ctypes.Structure):\n"
"    _fields_ = [(\"package_name\", ctypes.c_char_p),\n"
"                (\"class_name\", ctypes.c_char_p)]\n"
"\n"
"class _PythonBinding(ctypes.Structure):\n"
"    _fields_ = [(\"module_name\", ctypes.c_char_p)]\n"
"\n"
"class _RubyBinding(ctypes.Structure):\n"
"    _fields_ = [(\"module_name\", ctypes.c_char_p)]\n"
"\n"
"class _GoBinding(ctypes.Structure):\n"
"    _fields_ = [(\"package_name\", ctypes.c_char_p)]\n"
"\n"
"class _NamespaceManifest(ctypes.Structure):\n"
"    _fields_ = [(\"namespace_name\", ctypes.c_char_p),\n"
"                (\"input_count\", ctypes.c_int),\n"
"                (\"inputs\", _InputDecl * 64),\n"
"                (\"event_count\", ctypes.c_int),\n"
"                (\"events\", _EventDecl * 64),\n"
"                (\"java\", _JavaBinding),\n"
"                (\"python\", _PythonBinding),\n"
"                (\"ruby\", _RubyBinding),\n"
"                (\"go\", _GoBinding)]\n"
"\n"
"\n"
"class Manifest:\n"
"    \"\"\"Typed view of the namespace's compile-time manifest.\"\"\"\n"
"    def __init__(self, c_manifest: _NamespaceManifest):\n"
"        self.namespace_name = c_manifest.namespace_name.decode() if c_manifest.namespace_name else None\n"
"        self.inputs = [(c_manifest.inputs[i].name.decode(),\n"
"                        c_manifest.inputs[i].type_signature.decode())\n"
"                       for i in range(c_manifest.input_count)]\n"
"        self.events = [(c_manifest.events[i].name.decode(),\n"
"                        c_manifest.events[i].carries_type.decode())\n"
"                       for i in range(c_manifest.event_count)]\n"
"        self.java_package = c_manifest.java.package_name.decode() if c_manifest.java.package_name else None\n"
"        self.java_class   = c_manifest.java.class_name.decode()   if c_manifest.java.class_name   else None\n"
"        self.python_module = c_manifest.python.module_name.decode() if c_manifest.python.module_name else None\n"
"        self.ruby_module   = c_manifest.ruby.module_name.decode()   if c_manifest.ruby.module_name   else None\n"
"        self.go_package    = c_manifest.go.package_name.decode()    if c_manifest.go.package_name    else None\n"
"\n"
"    def __repr__(self):\n"
"        return f\"Manifest(namespace={self.namespace_name!r}, inputs={self.inputs}, events={self.events})\"\n"
"\n");

    /* Default lib path — relative to where the .py lives. The user can
     * override by passing lib_path to the constructor. */
    const char* lib_basename = strrchr(lib_path, '/');
    lib_basename = lib_basename ? lib_basename + 1 : lib_path;
    fprintf(f,
"# Default location of the namespace .so/.dylib. The constructor accepts\n"
"# an override for projects that ship the lib elsewhere.\n"
"_DEFAULT_LIB = pathlib.Path(__file__).parent / \"%s\"\n"
"\n"
"\n"
"class %s:\n"
"    \"\"\"Aether namespace `%s` exposed as a Python class.\"\"\"\n"
"\n"
"    def __init__(self, lib_path: Optional[str] = None):\n"
"        self._lib = ctypes.CDLL(str(lib_path) if lib_path else str(_DEFAULT_LIB))\n"
"        self._callbacks: List = []  # keep refs so the C side keeps working\n"
"\n"
"        # Discovery\n"
"        self._lib.aether_describe.restype = ctypes.POINTER(_NamespaceManifest)\n"
"        self._lib.aether_describe.argtypes = []\n"
"\n"
"        # Event registration (declared in runtime/aether_host.h)\n"
"        self._event_handler_t = ctypes.CFUNCTYPE(None, ctypes.c_int64)\n"
"        self._lib.aether_event_register.restype  = ctypes.c_int\n"
"        self._lib.aether_event_register.argtypes = [ctypes.c_char_p, self._event_handler_t]\n"
"\n",
        lib_basename, cls, m->ns_name);

    /* Bind each script function. */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;

        const char* ret_ct = py_ctype_for(fn->ret);
        if (!ret_ct) {
            fprintf(stderr, "Warning: skipping Python binding for %s, return type %s not supported\n",
                    fn->name, fn->ret);
            continue;
        }

        /* Verify all params are bindable. */
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!py_ctype_for(fn->params[p].type)) {
                fprintf(stderr, "Warning: skipping Python binding for %s, param %s has unsupported type %s\n",
                        fn->name, fn->params[p].name, fn->params[p].type);
                ok = 0;
                break;
            }
        }
        if (!ok) continue;

        /* C-side aether_<name> bind: argtypes + restype. A string result is
         * the counted string's handle (#2931), read and given back below. */
        fprintf(f, "        self._lib.aether_%s.restype = %s\n", fn->name,
                strcmp(fn->ret, "void") == 0 ? "None"
                : strcmp(fn->ret, "string") == 0 ? "ctypes.c_void_p" : ret_ct);
        fprintf(f, "        self._lib.aether_%s.argtypes = [", fn->name);
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            fputs(py_ctype_for(fn->params[p].type), f);
        }
        fprintf(f, "]\n");
    }
    /* #2931: a string an export returns is read through these and given
     * back to the library's runtime, which made it. */
    fprintf(f,
"        self._lib.aether_string_data.restype = ctypes.c_void_p\n"
"        self._lib.aether_string_data.argtypes = [ctypes.c_void_p]\n"
"        self._lib.aether_string_length.restype = ctypes.c_size_t\n"
"        self._lib.aether_string_length.argtypes = [ctypes.c_void_p]\n"
"        self._string_release = self._lib.%s\n"
"        self._string_release.restype = None\n"
"        self._string_release.argtypes = [ctypes.c_void_p]\n", str_release);

    fprintf(f, "\n");

    /* Per-input setter — stores Python-side, no C call yet (inputs are
     * consumed by scripts at execution time; passing them through is
     * future work tied to host_call(). For v1, set_<input> is a no-op
     * placeholder so the API surface is consistent.) */
    for (int i = 0; i < m->input_count; i++) {
        fprintf(f,
"    def set_%s(self, value):\n"
"        \"\"\"Stash %s for the script to read. v1: stored on the instance only;\n"
"        a future host_call() bridge will surface it to the running script.\"\"\"\n"
"        self.%s = value\n"
"\n",
            m->inputs[i].name, m->inputs[i].name, m->inputs[i].name);
    }

    /* Per-event registration. */
    for (int i = 0; i < m->event_count; i++) {
        const char* ev = m->events[i].name;
        fprintf(f,
"    def on_%s(self, handler: Callable[[int], None]):\n"
"        \"\"\"Register a handler for the `%s` event. Holds the callback ref so\n"
"        Python's GC doesn't reclaim the trampoline while C still has a pointer.\"\"\"\n"
"        cb = self._event_handler_t(handler)\n"
"        self._callbacks.append(cb)  # keepalive\n"
"        rc = self._lib.aether_event_register(b\"%s\", cb)\n"
"        if rc != 0:\n"
"            raise RuntimeError(f\"aether_event_register(%s) failed: rc={rc}\")\n"
"\n",
            ev, ev, ev, ev);
    }

    /* Per-function method wrapper. */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        if (!py_ctype_for(fn->ret)) continue;
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!py_ctype_for(fn->params[p].type)) { ok = 0; break; }
        }
        if (!ok) continue;

        fprintf(f, "    def %s(self", fn->name);
        for (int p = 0; p < fn->param_count; p++) {
            fprintf(f, ", %s", fn->params[p].name);
        }
        fprintf(f, "):\n");
        fprintf(f, "        \"\"\"Call the Aether function `%s`.\"\"\"\n", fn->name);

        /* Marshal string args via .encode() */
        for (int p = 0; p < fn->param_count; p++) {
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "        _%s = %s.encode() if isinstance(%s, str) else %s\n",
                        fn->params[p].name, fn->params[p].name,
                        fn->params[p].name, fn->params[p].name);
            }
        }

        fprintf(f, "        result = self._lib.aether_%s(", fn->name);
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "_%s", fn->params[p].name);
            } else {
                fprintf(f, "%s", fn->params[p].name);
            }
        }
        fprintf(f, ")\n");

        /* A string result: its bytes, every one of them, then the handle
         * given back (#2931). */
        if (strcmp(fn->ret, "string") == 0) {
            fprintf(f,
"        if not result:\n"
"            return None\n"
"        try:\n"
"            return ctypes.string_at(self._lib.aether_string_data(result),\n"
"                                    self._lib.aether_string_length(result)).decode()\n"
"        finally:\n"
"            self._string_release(result)\n");
        } else if (strcmp(fn->ret, "void") == 0) {
            fprintf(f, "        return None\n");
        } else {
            fprintf(f, "        return result\n");
        }
        fprintf(f, "\n");
    }

    /* describe() */
    fprintf(f,
"    def describe(self) -> Manifest:\n"
"        \"\"\"Return the namespace's compile-time manifest as a typed view.\"\"\"\n"
"        ptr = self._lib.aether_describe()\n"
"        if not ptr:\n"
"            raise RuntimeError(\"aether_describe returned NULL\")\n"
"        return Manifest(ptr.contents)\n");

    fclose(f);
    printf("Generated Python SDK: %s\n", out_path);
    free(cls);
    free(out_path);
    return 0;
}

/* Generate the Ruby SDK file. Single self-contained .rb that uses
 * Fiddle (Ruby's stdlib FFI). Same shape as the Python SDK — the
 * pattern translates almost line-for-line. The user-facing API:
 *
 *     require_relative 'calc_sdk'
 *     ns = CalcSdk::Calc.new('./libcalc.so')
 *     ns.set_limit(100)
 *     ns.on_computed { |id| puts "computed #{id}" }
 *     ns.double_it(7)               # => 14
 *     ns.describe.namespace_name    # => "calc"
 */
static int emit_ruby_sdk(const CapturedManifest* m,
                         const CapturedFunction* fns, int fn_count,
                         const char* lib_path,
                         const char* out_dir,
                           const char* str_release) {
    if (!m->rb_module[0]) return 0;  /* no ruby binding declared */

    char* out_path = ae_path_printf("%s/%s.rb", out_dir, m->rb_module);
    FILE* f = fopen(out_path, "w");
    if (!f) {
        fprintf(stderr, "Error: cannot write %s\n", out_path);
        free(out_path);
        return -1;
    }

    /* Module name from the manifest's `ruby("module")` declaration —
     * conventionally snake_case. Class name is the namespace's name
     * mapped to CamelCase. */
    char* outer_module = camel_of(m->rb_module);
    char* cls = camel_of(m->ns_name);

    const char* lib_basename = strrchr(lib_path, '/');
    lib_basename = lib_basename ? lib_basename + 1 : lib_path;

    fprintf(f,
"# Auto-generated Aether namespace binding for `%s`.\n"
"#\n"
"# Do not edit by hand, regenerated by `ae build --namespace`.\n"
"#\n"
"# Usage:\n"
"#     require_relative '%s'\n"
"#     ns = %s::%s.new\n"
"#     ns.on_<event> { |id| ... }\n"
"#     ns.set_<input>(value)\n"
"#     result = ns.<function>(args)\n"
"#\n"
"# Requires Ruby's stdlib Fiddle module (ships with MRI Ruby 1.9.2+).\n"
"require 'fiddle'\n"
"require 'fiddle/import'\n"
"\n"
"module %s\n"
"\n"
"# Default location of the namespace .so/.dylib. Constructor accepts an\n"
"# override for projects that ship the lib elsewhere.\n"
"DEFAULT_LIB = File.expand_path('%s', __dir__)\n"
"\n",
        m->ns_name, m->rb_module, outer_module, cls, outer_module, lib_basename);

    /* Manifest mirror — tied to runtime/aether_host.h. Layout MUST stay
     * binary-compatible. */
    fprintf(f,
"# Mirror of AetherNamespaceManifest in runtime/aether_host.h.\n"
"# Layout MUST stay in sync with the C struct, change both at once.\n"
"# These mirror types are unused at runtime today (the Manifest class\n"
"# walks the struct manually with raw pointer reads to avoid CStruct\n"
"# version differences across Fiddle releases) but document the layout\n"
"# for future readers.\n"
"\n");

    /* Manifest typed view — populated from the ptr returned by
     * aether_describe. Walks the same fields as Python's Manifest class. */
    fprintf(f,
"class Manifest\n"
"  attr_reader :namespace_name, :inputs, :events,\n"
"              :java_package, :java_class, :python_module,\n"
"              :ruby_module, :go_package\n"
"\n"
"  def initialize(raw_ptr)\n"
"    base = raw_ptr.to_i\n"
"    # namespace_name: const char* at offset 0\n"
"    @namespace_name = _read_cstr_at(base, 0)\n"
"    # input_count: int at offset 8 (after const char* on 64-bit)\n"
"    input_count = _read_int_at(base, 8)\n"
"    # inputs: AetherInputDecl[64] at offset 16 (4 bytes int + 4 padding)\n"
"    @inputs = []\n"
"    input_count.times do |i|\n"
"      off = 16 + i * 16  # each entry: 2 pointers = 16 bytes on 64-bit\n"
"      @inputs << [_read_cstr_at(base, off), _read_cstr_at(base, off + 8)]\n"
"    end\n"
"    # event_count: int at offset 16 + 16*64 = 1040\n"
"    events_base = 16 + 16 * 64\n"
"    event_count = _read_int_at(base, events_base)\n"
"    @events = []\n"
"    events_arr = events_base + 8  # skip int + 4 padding\n"
"    event_count.times do |i|\n"
"      off = events_arr + i * 16\n"
"      @events << [_read_cstr_at(base, off), _read_cstr_at(base, off + 8)]\n"
"    end\n"
"    # bindings: AetherJavaBinding (16 bytes), AetherPythonBinding (8),\n"
"    #          AetherRubyBinding (8), AetherGoBinding (8)\n"
"    bindings = events_arr + 16 * 64\n"
"    @java_package   = _read_cstr_at(base, bindings)\n"
"    @java_class     = _read_cstr_at(base, bindings + 8)\n"
"    @python_module  = _read_cstr_at(base, bindings + 16)\n"
"    @ruby_module    = _read_cstr_at(base, bindings + 24)\n"
"    @go_package     = _read_cstr_at(base, bindings + 32)\n"
"  end\n"
"\n"
"  def to_s\n"
"    \"Manifest(namespace=#{@namespace_name.inspect}, inputs=#{@inputs.size}, events=#{@events.size})\"\n"
"  end\n"
"\n"
"  private\n"
"\n"
"  def _read_cstr_at(base, offset)\n"
"    # Each pointer field is 8 bytes on 64-bit. Fiddle::Pointer.new(addr)\n"
"    # gives us a typed view; reading the pointer slot then dereferencing\n"
"    # the pointer yields the C string.\n"
"    slot = Fiddle::Pointer.new(base + offset)\n"
"    addr = slot[0, Fiddle::SIZEOF_VOIDP].unpack1('Q')\n"
"    return nil if addr.zero?\n"
"    Fiddle::Pointer.new(addr).to_s\n"
"  end\n"
"\n"
"  def _read_int_at(base, offset)\n"
"    slot = Fiddle::Pointer.new(base + offset)\n"
"    slot[0, 4].unpack1('l')\n"
"  end\n"
"end\n"
"\n");

    /* The main SDK class. Wrap the Fiddle dlopen handle and bind every
     * exported function once at constructor time. */
    fprintf(f,
"class %s\n"
"  attr_accessor",
        cls);
    /* List the input ivars as accessors. */
    for (int i = 0; i < m->input_count; i++) {
        fprintf(f, "%s :%s", i == 0 ? "" : ",", m->inputs[i].name);
    }
    if (m->input_count == 0) fprintf(f, " :_unused");
    fprintf(f, "\n\n");

    fprintf(f,
"  def initialize(lib_path = nil)\n"
"    @lib = Fiddle.dlopen(lib_path || DEFAULT_LIB)\n"
"    @callbacks = []  # keepalive, the C side holds raw fn pointers\n"
"\n"
"    # Discovery + event registration helpers from runtime/aether_host.h.\n"
"    @h_aether_describe = Fiddle::Function.new(\n"
"      @lib['aether_describe'], [], Fiddle::TYPE_VOIDP)\n"
"    @h_aether_event_register = Fiddle::Function.new(\n"
"      @lib['aether_event_register'],\n"
"      [Fiddle::TYPE_VOIDP, Fiddle::TYPE_VOIDP],\n"
"      Fiddle::TYPE_INT)\n"
"\n");

    /* Bind each script function. */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        const char* ret_ft = rb_fiddle_type_for(fn->ret);
        if (!ret_ft) {
            fprintf(stderr, "Warning: skipping Ruby binding for %s, return type %s not supported\n",
                    fn->name, fn->ret);
            continue;
        }
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!rb_fiddle_type_for(fn->params[p].type)) {
                fprintf(stderr, "Warning: skipping Ruby binding for %s, param %s has unsupported type %s\n",
                        fn->name, fn->params[p].name, fn->params[p].type);
                ok = 0; break;
            }
        }
        if (!ok) continue;

        fprintf(f, "    @h_%s = Fiddle::Function.new(\n", fn->name);
        fprintf(f, "      @lib['aether_%s'],\n", fn->name);
        fprintf(f, "      [");
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            fputs(rb_fiddle_type_for(fn->params[p].type), f);
        }
        fprintf(f, "],\n");
        fprintf(f, "      %s)\n", ret_ft);
    }
    /* #2931: a string an export returns is read through these and given
     * back to the library's runtime, which made it. */
    fprintf(f,
"    @h_aether_string_data = Fiddle::Function.new(\n"
"      @lib['aether_string_data'], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)\n"
"    @h_aether_string_length = Fiddle::Function.new(\n"
"      @lib['aether_string_length'], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_SIZE_T)\n"
"    @h_string_release = Fiddle::Function.new(\n"
"      @lib['%s'], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOID)\n", str_release);
    fprintf(f, "  end\n\n");

    /* Per-input setter. Ruby has accessors above; setX wraps for symmetry
     * with the Python/Java APIs. */
    for (int i = 0; i < m->input_count; i++) {
        fprintf(f,
"  def set_%s(value)\n"
"    # v1: stored on the instance only; future host_call() bridge will\n"
"    # surface it to the running script.\n"
"    @%s = value\n"
"  end\n\n",
            m->inputs[i].name, m->inputs[i].name);
    }

    /* Per-event handler with proper trampoline keepalive. Ruby methods
     * are snake_case, so PascalCase event names (OrderPlaced) become
     * on_order_placed. */
    for (int i = 0; i < m->event_count; i++) {
        const char* ev = m->events[i].name;
        char* ev_snake = snake_of(ev);
        fprintf(f,
"  # Register a handler for the `%s` event. The block receives the int64 id.\n"
"  # Holds the trampoline ref so Ruby's GC doesn't reclaim it while C still\n"
"  # has the function pointer.\n"
"  def on_%s(&handler)\n"
"    cb = Fiddle::Closure::BlockCaller.new(\n"
"      Fiddle::TYPE_VOID, [Fiddle::TYPE_LONG_LONG], &handler)\n"
"    @callbacks << cb  # keepalive\n"
"    name_ptr = Fiddle::Pointer[\"%s\"]\n"
"    rc = @h_aether_event_register.call(name_ptr, cb)\n"
"    raise \"aether_event_register(%s) failed: rc=#{rc}\" if rc != 0\n"
"  end\n\n",
            ev, ev_snake, ev, ev);
        free(ev_snake);
    }

    /* Per-function method. Marshal strings to/from C string pointers. */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        if (!rb_fiddle_type_for(fn->ret)) continue;
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!rb_fiddle_type_for(fn->params[p].type)) { ok = 0; break; }
        }
        if (!ok) continue;

        fprintf(f, "  def %s(", fn->name);
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            fprintf(f, "%s", fn->params[p].name);
        }
        fprintf(f, ")\n");

        /* Marshal string args to Fiddle::Pointer wrapped C strings. */
        for (int p = 0; p < fn->param_count; p++) {
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "    _%s = %s.is_a?(String) ? Fiddle::Pointer[%s] : %s\n",
                        fn->params[p].name, fn->params[p].name,
                        fn->params[p].name, fn->params[p].name);
            }
        }

        fprintf(f, "    result = @h_%s.call(", fn->name);
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "_%s", fn->params[p].name);
            } else {
                fprintf(f, "%s", fn->params[p].name);
            }
        }
        fprintf(f, ")\n");

        if (strcmp(fn->ret, "string") == 0) {
            /* result is the counted string's handle (#2931): its bytes,
             * every one of them, then the handle given back. */
            fprintf(f,
"    return nil if result.nil? || result.to_i == 0\n"
"    begin\n"
"      Fiddle::Pointer.new(@h_aether_string_data.call(result).to_i)\n"
"        .to_s(@h_aether_string_length.call(result))\n"
"    ensure\n"
"      @h_string_release.call(result)\n"
"    end\n");
        } else if (strcmp(fn->ret, "void") == 0) {
            fprintf(f, "    nil\n");
        } else {
            fprintf(f, "    result\n");
        }
        fprintf(f, "  end\n\n");
    }

    /* describe() */
    fprintf(f,
"  # Return the namespace's compile-time manifest as a typed view.\n"
"  def describe\n"
"    ptr = @h_aether_describe.call\n"
"    raise 'aether_describe returned NULL' if ptr.nil? || ptr.to_i == 0\n"
"    Manifest.new(Fiddle::Pointer.new(ptr.to_i))\n"
"  end\n"
"end  # class\n"
"\n"
"end  # module\n");

    fclose(f);
    printf("Generated Ruby SDK: %s\n", out_path);
    free(outer_module);
    free(cls);
    free(out_path);
    return 0;
}

/* Map an Aether type to the Panama ValueLayout symbolic name (used in
 * FunctionDescriptor) and to the Java method-handle invokeExact return
 * cast / param type. Returns NULL if the type isn't representable. */
static const char* java_layout_for(const char* aether_type) {
    if (strcmp(aether_type, "int")    == 0) return "JAVA_INT";
    if (strcmp(aether_type, "long")   == 0) return "JAVA_LONG";
    if (strcmp(aether_type, "ulong")  == 0) return "JAVA_LONG";   /* signed view */
    if (strcmp(aether_type, "float")  == 0) return "JAVA_FLOAT";
    if (strcmp(aether_type, "bool")   == 0) return "JAVA_INT";
    if (strcmp(aether_type, "string") == 0) return "ADDRESS";
    if (strcmp(aether_type, "ptr")    == 0) return "ADDRESS";
    return NULL;
}
static const char* java_jtype_for(const char* aether_type) {
    if (strcmp(aether_type, "int")    == 0) return "int";
    if (strcmp(aether_type, "long")   == 0) return "long";
    if (strcmp(aether_type, "ulong")  == 0) return "long";
    if (strcmp(aether_type, "float")  == 0) return "float";
    if (strcmp(aether_type, "bool")   == 0) return "int";
    if (strcmp(aether_type, "string") == 0) return "String";
    if (strcmp(aether_type, "ptr")    == 0) return "MemorySegment";
    if (strcmp(aether_type, "void")   == 0) return "void";
    return NULL;
}

/* Convert snake_case to camelCase for Java method names. Simpler than
 * to_camel above — Java methods start lowercase. */
static void to_lower_camel(const char* in, char* out, size_t out_size) {
    size_t i = 0;
    int next_upper = 0;
    int first = 1;
    for (const char* p = in; *p && i + 1 < out_size; p++) {
        if (*p == '_') { next_upper = 1; continue; }
        if (first) { out[i++] = (char)tolower((unsigned char)*p); first = 0; }
        else       { out[i++] = next_upper ? (char)toupper((unsigned char)*p) : *p; }
        next_upper = 0;
    }
    out[i] = '\0';
}

/* Generate a Java SDK file. Targets Java 22+ (Panama stable). The
 * generated class is self-contained — no external deps beyond the JDK
 * — so consumers compile with `javac` and run with
 *   java --enable-native-access=ALL-UNNAMED -cp ... MyApp
 * (or the more restrictive --enable-native-access=<module>). */
static int emit_java_sdk(const CapturedManifest* m,
                         const CapturedFunction* fns, int fn_count,
                         const char* lib_path,
                         const char* out_dir,
                           const char* str_release) {
    if (!m->java_class[0] || !m->java_pkg[0]) return 0;

    /* package name → directory path: com.example.foo → com/example/foo.
     * Whole (#2888): cut at 1024 bytes, the dots were rewritten from an
     * offset past the cut, and the file went elsewhere. */
    char* pkg_dir = ae_path_printf("%s/%s", out_dir, m->java_pkg);
    for (char* p = pkg_dir + strlen(out_dir); *p; p++) {
        if (*p == '.') *p = '/';
    }
    mkdirs(pkg_dir);

    char* out_path = ae_path_printf("%s/%s.java", pkg_dir, m->java_class);
    free(pkg_dir);
    FILE* f = fopen(out_path, "w");
    if (!f) {
        fprintf(stderr, "Error: cannot write %s\n", out_path);
        free(out_path);
        return -1;
    }

    /* Default lib path — relative to the .java's compiled class location
     * is brittle, so we accept a constructor argument and document the
     * default as the basename of the .so for users who put both files
     * side by side in their resources. */
    const char* lib_basename = strrchr(lib_path, '/');
    lib_basename = lib_basename ? lib_basename + 1 : lib_path;

    fprintf(f,
"/*\n"
" * Auto-generated Aether namespace binding for `%s`.\n"
" * Do not edit by hand, regenerated by `ae build --namespace`.\n"
" *\n"
" * Requires Java 22+ (Foreign Function & Memory API). Run with:\n"
" *   java --enable-native-access=ALL-UNNAMED -cp ... YourApp\n"
" *\n"
" * Usage:\n"
" *   %s.%s ns = new %s.%s(\"./%s\");\n"
" *   ns.on<EventName>(id -> ...);\n"
" *   ns.set<InputName>(value);\n"
" *   var result = ns.<functionName>(args);\n"
" */\n"
"package %s;\n"
"\n"
"import java.lang.foreign.*;\n"
"import java.lang.invoke.*;\n"
"import java.nio.file.*;\n"
"import java.util.*;\n"
"import java.util.function.*;\n"
"import static java.lang.foreign.ValueLayout.*;\n"
"\n",
        m->ns_name,
        m->java_pkg, m->java_class, m->java_pkg, m->java_class, lib_basename,
        m->java_pkg);

    /* Class header + state. */
    fprintf(f,
"public class %s implements AutoCloseable {\n"
"\n"
"    private final Arena arena = Arena.ofShared();\n"
"    private final SymbolLookup lib;\n"
"    private final Linker linker = Linker.nativeLinker();\n"
"\n"
"    /** Holds upcall stubs so the JVM doesn't reclaim them while the\n"
"     *  C side still has function pointers. */\n"
"    private final List<MemorySegment> _callbackKeepalive = new ArrayList<>();\n"
"\n",
        m->java_class);

    /* Cached method handles for every function + the runtime helpers. */
    fprintf(f,
"    private final MethodHandle h_aether_event_register;\n"
"    private final MethodHandle h_aether_describe;\n"
"    private final MethodHandle h_string_data;\n"
"    private final MethodHandle h_string_length;\n"
"    private final MethodHandle h_string_release;\n");
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        if (!java_jtype_for(fn->ret)) continue;
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!java_jtype_for(fn->params[p].type)) { ok = 0; break; }
        }
        if (!ok) continue;
        fprintf(f, "    private final MethodHandle h_%s;\n", fn->name);
    }

    /* Input fields (v1: stored on the instance, public so callers can
     * also read them back). */
    fprintf(f, "\n");
    for (int i = 0; i < m->input_count; i++) {
        /* Input types come from the manifest as freeform strings
         * ("int", "string", "fn(string) -> bool", "map", etc.). For v1,
         * Java fields are typed only when the type is in the simple
         * vocabulary; everything else falls back to Object. */
        const char* jt = java_jtype_for(m->inputs[i].type);
        if (!jt) jt = "Object";
        fprintf(f, "    public %s %s;\n", jt, m->inputs[i].name);
    }
    fprintf(f, "\n");

    /* Constructor */
    fprintf(f,
"    public %s(String libPath) {\n"
"        this.lib = SymbolLookup.libraryLookup(Path.of(libPath), arena);\n"
"        h_aether_event_register = linker.downcallHandle(\n"
"            lib.find(\"aether_event_register\").orElseThrow(),\n"
"            FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS));\n"
"        h_aether_describe = linker.downcallHandle(\n"
"            lib.find(\"aether_describe\").orElseThrow(),\n"
"            FunctionDescriptor.of(ADDRESS));\n"
"        h_string_data = linker.downcallHandle(\n"
"            lib.find(\"aether_string_data\").orElseThrow(),\n"
"            FunctionDescriptor.of(ADDRESS, ADDRESS));\n"
"        h_string_length = linker.downcallHandle(\n"
"            lib.find(\"aether_string_length\").orElseThrow(),\n"
"            FunctionDescriptor.of(JAVA_LONG, ADDRESS));\n"
"        h_string_release = linker.downcallHandle(\n"
"            lib.find(\"%s\").orElseThrow(),\n"
"            FunctionDescriptor.ofVoid(ADDRESS));\n",
        m->java_class, str_release);

    /* Bind each script function. */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        if (!java_jtype_for(fn->ret)) continue;
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!java_jtype_for(fn->params[p].type)) { ok = 0; break; }
        }
        if (!ok) {
            fprintf(stderr, "Warning: skipping Java binding for %s, unsupported type\n", fn->name);
            continue;
        }
        fprintf(f, "        h_%s = linker.downcallHandle(\n", fn->name);
        fprintf(f, "            lib.find(\"aether_%s\").orElseThrow(),\n", fn->name);
        fprintf(f, "            FunctionDescriptor.");
        if (strcmp(fn->ret, "void") == 0) {
            fprintf(f, "ofVoid(");
            for (int p = 0; p < fn->param_count; p++) {
                if (p > 0) fputs(", ", f);
                fputs(java_layout_for(fn->params[p].type), f);
            }
            fputs("));\n", f);
        } else {
            fprintf(f, "of(%s", java_layout_for(fn->ret));
            for (int p = 0; p < fn->param_count; p++) {
                fprintf(f, ", %s", java_layout_for(fn->params[p].type));
            }
            fputs("));\n", f);
        }
    }
    fprintf(f, "    }\n\n");

    /* Per-input setter (camelCase). */
    for (int i = 0; i < m->input_count; i++) {
        char* input_camel = camel_of(m->inputs[i].name);
        const char* jt = java_jtype_for(m->inputs[i].type);
        if (!jt) jt = "Object";
        fprintf(f,
"    public void set%s(%s value) {\n"
"        /* v1: stored on the instance; future host_call() will surface to script. */\n"
"        this.%s = value;\n"
"    }\n\n",
            input_camel, jt, m->inputs[i].name);
        free(input_camel);
    }

    /* Per-event registrar: on<EventName>(LongConsumer handler). */
    for (int i = 0; i < m->event_count; i++) {
        const char* ev = m->events[i].name;
        char* ev_camel = camel_of(ev);
        fprintf(f,
"    public void on%s(LongConsumer handler) {\n"
"        try {\n"
"            /* Look up LongConsumer.accept (a public interface method) and\n"
"             * bind to the user-supplied lambda. We don't bind directly\n"
"             * via lookup().bind(handler, ...) because the lambda's class\n"
"             * is nestmate-private and the lookup from this generated\n"
"             * class can't reach it. */\n"
"            MethodHandle target = MethodHandles.publicLookup()\n"
"                .findVirtual(LongConsumer.class, \"accept\",\n"
"                    MethodType.methodType(void.class, long.class))\n"
"                .bindTo(handler);\n"
"            MemorySegment stub = linker.upcallStub(\n"
"                target,\n"
"                FunctionDescriptor.ofVoid(JAVA_LONG),\n"
"                arena);\n"
"            _callbackKeepalive.add(stub);\n"
"            int rc = (int) h_aether_event_register.invokeExact(\n"
"                arena.allocateFrom(\"%s\"), stub);\n"
"            if (rc != 0) throw new RuntimeException(\"aether_event_register %s: rc=\" + rc);\n"
"        } catch (Throwable t) { throw new RuntimeException(t); }\n"
"    }\n\n",
            ev_camel, ev, ev);
        free(ev_camel);
    }

    /* Per-function method (lowerCamel). */
    for (int i = 0; i < fn_count; i++) {
        const CapturedFunction* fn = &fns[i];
        if (is_skipped_function(fn->name)) continue;
        if (!java_jtype_for(fn->ret)) continue;
        int ok = 1;
        for (int p = 0; p < fn->param_count; p++) {
            if (!java_jtype_for(fn->params[p].type)) { ok = 0; break; }
        }
        if (!ok) continue;

        /* lowerCamel is never longer than the name it is made from, so a
         * buffer the name's size holds it whole, whatever the length. */
        size_t m_cap = strlen(fn->name) + 1;
        char* m_camel = malloc(m_cap);
        if (!m_camel) {
            fprintf(stderr, "Error: out of memory writing the Java SDK\n");
            exit(1);
        }
        to_lower_camel(fn->name, m_camel, m_cap);
        const char* jret = java_jtype_for(fn->ret);

        fprintf(f, "    public %s %s(", jret, m_camel);
        free(m_camel);
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            fprintf(f, "%s %s", java_jtype_for(fn->params[p].type), fn->params[p].name);
        }
        fprintf(f, ") {\n");
        fprintf(f, "        try {\n");

        /* Marshal string args via arena.allocateFrom. */
        for (int p = 0; p < fn->param_count; p++) {
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "            MemorySegment _%s = arena.allocateFrom(%s);\n",
                        fn->params[p].name, fn->params[p].name);
            }
        }

        /* Build the invokeExact arg list. */
        const char* invoke_cast =
            strcmp(jret, "void")  == 0 ? "" :
            strcmp(jret, "int")   == 0 ? "(int) " :
            strcmp(jret, "long")  == 0 ? "(long) " :
            strcmp(jret, "float") == 0 ? "(float) " :
            "(MemorySegment) ";

        if (strcmp(jret, "void") == 0) {
            fprintf(f, "            h_%s.invokeExact(", fn->name);
        } else if (strcmp(fn->ret, "string") == 0) {
            fprintf(f, "            MemorySegment _r = (MemorySegment) h_%s.invokeExact(", fn->name);
        } else {
            fprintf(f, "            return %sh_%s.invokeExact(", invoke_cast, fn->name);
        }
        for (int p = 0; p < fn->param_count; p++) {
            if (p > 0) fputs(", ", f);
            if (strcmp(fn->params[p].type, "string") == 0) {
                fprintf(f, "_%s", fn->params[p].name);
            } else {
                fprintf(f, "%s", fn->params[p].name);
            }
        }
        fprintf(f, ");\n");

        if (strcmp(jret, "void") == 0) {
            /* nothing to return */
        } else if (strcmp(fn->ret, "string") == 0) {
            /* The counted string's handle (#2931): its bytes, every one
             * of them, then the handle given back. */
            fprintf(f,
"            if (_r.equals(MemorySegment.NULL)) return null;\n"
"            try {\n"
"                MemorySegment _d = (MemorySegment) h_string_data.invokeExact(_r);\n"
"                long _n = (long) h_string_length.invokeExact(_r);\n"
"                return new String(_d.reinterpret(_n).toArray(JAVA_BYTE),\n"
"                                  java.nio.charset.StandardCharsets.UTF_8);\n"
"            } finally {\n"
"                h_string_release.invokeExact(_r);\n"
"            }\n");
        }

        fprintf(f,
"        } catch (Throwable t) { throw new RuntimeException(t); }\n"
"    }\n\n");
    }

    /* Manifest accessor — describe(). */
    fprintf(f,
"    /** Native-side manifest layout, must mirror runtime/aether_host.h. */\n"
"    private static final MemoryLayout INPUT_DECL = MemoryLayout.structLayout(\n"
"        ADDRESS.withName(\"name\"),\n"
"        ADDRESS.withName(\"type_signature\"));\n"
"    private static final MemoryLayout EVENT_DECL = MemoryLayout.structLayout(\n"
"        ADDRESS.withName(\"name\"),\n"
"        ADDRESS.withName(\"carries_type\"));\n"
"\n"
"    /** Typed view of the namespace's compile-time manifest. */\n"
"    public static final class Manifest {\n"
"        public final String namespaceName;\n"
"        public final List<String[]> inputs;  // each: { name, type }\n"
"        public final List<String[]> events;  // each: { name, carries }\n"
"        public final String javaPackage, javaClass, pythonModule,\n"
"                            rubyModule, goPackage;\n"
"\n"
"        Manifest(String ns, List<String[]> in, List<String[]> ev,\n"
"                 String jp, String jc, String pm, String rm, String gp) {\n"
"            this.namespaceName = ns;\n"
"            this.inputs = in;\n"
"            this.events = ev;\n"
"            this.javaPackage = jp; this.javaClass = jc;\n"
"            this.pythonModule = pm; this.rubyModule = rm;\n"
"            this.goPackage = gp;\n"
"        }\n"
"        @Override public String toString() {\n"
"            return \"Manifest(namespace=\\\"\" + namespaceName + \"\\\", inputs=\" + inputs.size()\n"
"                + \", events=\" + events.size() + \")\";\n"
"        }\n"
"    }\n"
"\n"
"    /** Walk the AetherNamespaceManifest static struct in the .so and\n"
"     *  return a typed copy. Layout must stay in sync with the C struct. */\n"
"    public Manifest describe() {\n"
"        try {\n"
"            MemorySegment p = (MemorySegment) h_aether_describe.invokeExact();\n"
"            if (p.equals(MemorySegment.NULL))\n"
"                throw new RuntimeException(\"aether_describe returned NULL\");\n"
"            MemorySegment view = p.reinterpret(8 + 4 + 16 * 64 + 4 + 16 * 64 + 16 + 8 + 8 + 8 + 8);\n"
"            String ns = view.get(ADDRESS, 0).reinterpret(Long.MAX_VALUE).getString(0);\n"
"            int inputCount = view.get(JAVA_INT, 8);\n"
"            List<String[]> inputs = new ArrayList<>();\n"
"            long base = 16; // after namespace_name(8) + input_count(4) + 4 padding\n"
"            for (int i = 0; i < inputCount; i++) {\n"
"                long off = base + (long)i * 16;\n"
"                MemorySegment nm = view.get(ADDRESS, off);\n"
"                MemorySegment ty = view.get(ADDRESS, off + 8);\n"
"                inputs.add(new String[]{\n"
"                    nm.equals(MemorySegment.NULL) ? null : nm.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                    ty.equals(MemorySegment.NULL) ? null : ty.reinterpret(Long.MAX_VALUE).getString(0)});\n"
"            }\n"
"            long eventsBase = 16 + 16L * 64;     // after inputs[64]\n"
"            int eventCount = view.get(JAVA_INT, eventsBase);\n"
"            long eventsArr = eventsBase + 8;     // skip int+pad\n"
"            List<String[]> events = new ArrayList<>();\n"
"            for (int i = 0; i < eventCount; i++) {\n"
"                long off = eventsArr + (long)i * 16;\n"
"                MemorySegment nm = view.get(ADDRESS, off);\n"
"                MemorySegment ca = view.get(ADDRESS, off + 8);\n"
"                events.add(new String[]{\n"
"                    nm.equals(MemorySegment.NULL) ? null : nm.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                    ca.equals(MemorySegment.NULL) ? null : ca.reinterpret(Long.MAX_VALUE).getString(0)});\n"
"            }\n"
"            long bindings = eventsArr + 16L * 64;\n"
"            MemorySegment jp = view.get(ADDRESS, bindings);\n"
"            MemorySegment jc = view.get(ADDRESS, bindings + 8);\n"
"            MemorySegment pm = view.get(ADDRESS, bindings + 16);\n"
"            MemorySegment rm = view.get(ADDRESS, bindings + 24);\n"
"            MemorySegment gp = view.get(ADDRESS, bindings + 32);\n"
"            return new Manifest(ns, inputs, events,\n"
"                jp.equals(MemorySegment.NULL) ? null : jp.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                jc.equals(MemorySegment.NULL) ? null : jc.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                pm.equals(MemorySegment.NULL) ? null : pm.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                rm.equals(MemorySegment.NULL) ? null : rm.reinterpret(Long.MAX_VALUE).getString(0),\n"
"                gp.equals(MemorySegment.NULL) ? null : gp.reinterpret(Long.MAX_VALUE).getString(0));\n"
"        } catch (Throwable t) { throw new RuntimeException(t); }\n"
"    }\n"
"\n"
"    @Override public void close() { arena.close(); }\n"
"}\n");

    fclose(f);
    printf("Generated Java SDK: %s\n", out_path);
    free(out_path);
    return 0;
}

/* Driver: gather manifest + function list, dispatch to per-language emitters. */
static void emit_namespace_bindings(const char* manifest_path,
                                    const char* concat_path,
                                    const char* lib_path,
                                    const char* dir) {
    /* Run aetherc --emit-namespace-manifest to capture JSON, whole (#2888). */
    char* json = NULL;
    if (aetherc_capture_stdout_whole("--emit-namespace-manifest", manifest_path,
                                     NULL, &json) != 0) {
        fprintf(stderr, "Warning: --emit-namespace-manifest failed; skipping SDK generation\n");
        free(json);
        return;
    }

    CapturedManifest m;
    int parsed = parse_manifest_json(json, &m);
    free(json);
    if (parsed != 0) {
        fprintf(stderr, "Warning: could not parse manifest JSON; skipping SDK generation\n");
        captured_manifest_free(&m);
        return;
    }

    /* Run aetherc --list-functions on the synthetic concat file, and read
     * its list whole (#2888): a 16 KB buffer dropped the functions past it. */
    char* fn_list = NULL;
    if (aetherc_capture_stdout_whole("--list-functions", concat_path, NULL, &fn_list) != 0) {
        fprintf(stderr, "Warning: --list-functions failed; skipping SDK generation\n");
        free(fn_list);
        captured_manifest_free(&m);
        return;
    }

    CapturedFunction* fns = NULL;
    int fn_count = parse_function_list(fn_list, &fns);
    free(fn_list);

    /* #2931: a string an export returns is the caller's; the SDK gives it
     * back through the release the library exports, which the compiler
     * names. */
    char* str_release = NULL;
    char* query = ae_path_printf("--print-string-release%s", g_lib_id_flag);
    int qrc = aetherc_capture_stdout_whole(query, concat_path, NULL, &str_release);
    free(query);
    if (qrc != 0) {
        fprintf(stderr, "Warning: --print-string-release failed; skipping SDK generation\n");
        free(str_release);
        captured_manifest_free(&m);
        captured_functions_free(fns, fn_count);
        return;
    }
    for (size_t n = strlen(str_release); n > 0 && (str_release[n - 1] == '\n' ||
                                                    str_release[n - 1] == '\r'); n--)
        str_release[n - 1] = '\0';

    /* Determine where to write SDKs. Place them next to the .so so
     * users can `cp libfoo.so foo_module.py /target/` together. The
     * directory whole, as the library's path is (#2888). */
    char* out_dir = ae_path_printf("%s", lib_path);
    char* slash = strrchr(out_dir, '/');
    char* bslash = strrchr(out_dir, '\\');   /* a Windows -o path */
    if (bslash > slash) slash = bslash;
    if (slash) *slash = '\0';
    else { free(out_dir); out_dir = ae_path_printf("."); }

    if (m.py_module[0]) {
        emit_python_sdk(&m, fns, fn_count, lib_path, out_dir, str_release);
    }
    if (m.rb_module[0]) {
        emit_ruby_sdk(&m, fns, fn_count, lib_path, out_dir, str_release);
    }
    if (m.java_class[0] && m.java_pkg[0]) {
        emit_java_sdk(&m, fns, fn_count, lib_path, out_dir, str_release);
    }
    free(out_dir);
    free(str_release);
    captured_functions_free(fns, fn_count);
    captured_manifest_free(&m);

    (void)dir;  /* may be needed for relative-path resolution later */
}

// =============================================================================
// `ae build --namespace <dir>` — build a namespace into a single .so
//
// A namespace is a directory containing:
//   - manifest.ae               (declares namespace name, inputs, events,
//                                 bindings — see std.host module DSL)
//   - one or more sibling *.ae  (contribute their top-level functions
//                                 to the namespace; auto-discovered by
//                                 directory convention)
//
// The pipeline:
//   1. Find <dir>/manifest.ae. Error if missing.
//   2. Run aetherc --emit-namespace-describe to produce a .c stub
//      containing the static AetherNamespaceManifest + aether_describe().
//   3. Discover sibling .ae files (everything under <dir> except
//      manifest.ae and files marked @private — annotation deferred to
//      a later chunk; for v1 every sibling is included).
//   4. Concatenate all sibling .ae files into one synthetic .ae and
//      compile via the existing --emit=lib pipeline. (Single-file
//      compile fits the one-file-per-build constraint of aetherc.)
//   5. Link the describe.c stub alongside the resulting .c into a
//      single libnamespace.so.
//
// The default output is lib<namespace>.so (or .dylib on macOS), placed
// in the current directory unless -o is supplied.
// =============================================================================

#include <dirent.h>

static int build_namespace_with(const char* tmpdir, const char* dir, const char* output_name,
                                const char* manifest_path);

static int build_namespace_in(const char* tmpdir, int argc, char** argv) {
    const char* dir = NULL;
    const char* output_name = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--namespace") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_name = argv[++i];
        }
    }

    if (!dir) {
        fprintf(stderr, "Error: --namespace requires a directory argument\n");
        return 1;
    }
    if (!dir_exists(dir)) {
        fprintf(stderr, "Error: namespace directory '%s' not found\n", dir);
        return 1;
    }

    /* The manifest's path whole (#2888): cut at 1024 bytes, a long
     * directory's manifest was reported missing. */
    char* manifest_path = ae_path_printf("%s/manifest.ae", dir);
    int rc = build_namespace_with(tmpdir, dir, output_name, manifest_path);
    free(manifest_path);
    return rc;
}

static int build_namespace_with(const char* tmpdir, const char* dir, const char* output_name,
                                const char* manifest_path) {
    if (!path_exists(manifest_path)) {
        fprintf(stderr, "Error: %s not found, every namespace needs a manifest.ae\n", manifest_path);
        return 1;
    }

#ifdef __APPLE__
    const char* lib_ext = ".dylib";
#elif defined(_WIN32)
    const char* lib_ext = ".dll";
#else
    const char* lib_ext = ".so";
#endif

    /* Step 1: produce the describe.c stub from manifest.ae. */
    char describe_c[1056];  // tmpdir[1024] + "/aether_describe.c" + NUL
    snprintf(describe_c, sizeof(describe_c), "%s/aether_describe.c", tmpdir);
    /* Whole, as the manifest's path is (#2888). */
    char* cmd = ae_path_printf("\"%s\" --emit-namespace-describe \"%s\" \"%s\"",
                               tc.compiler, manifest_path, describe_c);
    /* Its stderr shown: a manifest aether_describe() cannot hold is
     * refused there, by name (#2888). */
    int described = run_cmd_show_warnings(cmd) == 0;
    if (!described) {
        fprintf(stderr, "Error: aetherc --emit-namespace-describe failed\n");
        fprintf(stderr, "       cmd: %s\n", cmd);
    }
    free(cmd);
    if (!described) return 1;
    if (!path_exists(describe_c)) {
        fprintf(stderr, "Error: describe stub was not produced at %s\n", describe_c);
        return 1;
    }

    /* Step 2: discover sibling .ae files (skip manifest.ae). Sort by
     * name for reproducible build output. */
    DIR* d = opendir(dir);
    if (!d) {
        fprintf(stderr, "Error: opendir(%s) failed\n", dir);
        return 1;
    }
    /* The scripts' paths, and the import lines seen below, are heap strings
     * in lists that grow, and each line is read whole (#2862): a path cut at
     * 512 bytes named another file, an import line cut at 128 was never
     * found again and was imported twice, and past 64 scripts the rest were
     * dropped. */
    char** siblings = NULL;
    int    sibling_count = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        const char* name = ent->d_name;
        size_t n = strlen(name);
        if (n < 4) continue;
        if (strcmp(name + n - 3, ".ae") != 0) continue;
        if (strcmp(name, "manifest.ae") == 0) continue;
        char** grown = realloc(siblings, sizeof(char*) * (size_t)(sibling_count + 1));
        if (!grown) {
            fprintf(stderr, "Error: out of memory listing the namespace's scripts\n");
            exit(1);
        }
        siblings = grown;
        siblings[sibling_count++] = ae_path_printf("%s/%s", dir, name);
    }
    closedir(d);

    if (sibling_count == 0) {
        fprintf(stderr, "Error: namespace '%s' contains a manifest but no scripts (*.ae)\n", dir);
        return 1;
    }

    /* sort with qsort+strcmp for determinism */
    for (int i = 1; i < sibling_count; i++) {
        for (int j = i; j > 0 && strcmp(siblings[j], siblings[j-1]) < 0; j--) {
            char* tmp = siblings[j];
            siblings[j] = siblings[j-1];
            siblings[j-1] = tmp;
        }
    }

    /* Step 3: concatenate the siblings into one synthetic .ae. We
     * deduplicate `import` lines (a script uses `import std.host` for
     * notify/manifest builders; concatenating two such siblings would
     * import twice). Everything else passes through unchanged. */
    char concat_path[1056];  // tmpdir[1024] + "/_namespace.ae" + NUL
    snprintf(concat_path, sizeof(concat_path), "%s/_namespace.ae", tmpdir);
    FILE* concat = fopen(concat_path, "w");
    int failed = !concat;
    if (!concat) perror("fopen concat");

    /* Track imports we've already emitted to avoid duplicates. */
    char** seen_imports = NULL;
    int    seen_count = 0;
    int    has_main = 0;
    char*  line = NULL;
    size_t line_cap = 0;

    for (int i = 0; i < sibling_count && !failed; i++) {
        FILE* in = fopen(siblings[i], "r");
        if (!in) {
            fprintf(stderr, "Error: cannot read sibling %s\n", siblings[i]);
            failed = 1;
            break;
        }
        fprintf(concat, "// === from %s ===\n", siblings[i]);
        int first_line = 1;
        while (ae_read_line(in, &line, &line_cap) > 0) {
            /* #2999: a byte order mark starting a sibling is no part of its
             * text, and inside the concatenation it would be in the middle
             * of the file. */
            const char* text = line + (first_line ? aether_source_bom_length(line) : 0);
            first_line = 0;
            /* Detect duplicate import lines. */
            const char* p = text;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "import ", 7) == 0) {
                int dup = 0;
                for (int s = 0; s < seen_count; s++) {
                    if (strcmp(seen_imports[s], p) == 0) { dup = 1; break; }
                }
                if (dup) continue;
                char** grown = realloc(seen_imports, sizeof(char*) * (size_t)(seen_count + 1));
                if (!grown) {
                    fprintf(stderr, "Error: out of memory concatenating the namespace\n");
                    exit(1);
                }
                seen_imports = grown;
                seen_imports[seen_count++] = ae_path_printf("%s", p);
            }
            /* Skip duplicate main()s — keep only the first. `fn main()` is
             * the same declaration spelled with `fn`. */
            if (strncmp(p, "main(", 5) == 0 || strncmp(p, "main (", 6) == 0 ||
                strncmp(p, "fn main(", 8) == 0 || strncmp(p, "fn main (", 9) == 0) {
                if (has_main) {
                    /* Skip until matching close brace. Naive but
                     * sufficient for a synthesized namespace where
                     * scripts shouldn't normally have main(). */
                    int depth = 0;
                    int seen_open = 0;
                    while (ae_read_line(in, &line, &line_cap) > 0) {
                        for (char* q = line; *q; q++) {
                            if (*q == '{') { depth++; seen_open = 1; }
                            else if (*q == '}') { depth--; if (seen_open && depth <= 0) goto done_main; }
                        }
                    }
                done_main:
                    continue;
                }
                has_main = 1;
            }
            fputs(text, concat);
        }
        fputs("\n", concat);
        fclose(in);
    }
    free(line);
    for (int s = 0; s < seen_count; s++) free(seen_imports[s]);
    free(seen_imports);
    for (int i = 0; i < sibling_count; i++) free(siblings[i]);
    free(siblings);
    if (failed) {
        if (concat) fclose(concat);
        return 1;
    }

    /* If no script declared main(), emit a synthetic one so --emit=lib
     * is happy (it tolerates main() but the lib drops it). */
    if (!has_main) {
        fputs("\nmain() {}\n", concat);
    }
    fclose(concat);

    /* Step 4: derive the output library path. The artifacts live INSIDE
     * <dir> by default so they sit next to the manifest and scripts that
     * produced them — easy to ship as a unit. -o overrides that.
     *
     * Naming: lib<basename>.so (or .dylib), where <basename> is the
     * tail component of <dir>:
     *   --namespace trading/   →  trading/libtrading.so
     *   --namespace .          →  ./lib<cwd_basename>.so
     */
    /* Normalize dir: strip trailing slash so target_dir works for both
     * "aether" and "aether/". The directory, the library's name and its
     * paths below are built whole (#2888): cut at 1024, 512 and 256
     * bytes, a long one named another library, or the -o path of the
     * build and the path renamed to parted ways. */
    char* target_dir = ae_path_printf("%s", dir);
    {
        size_t dlen = strlen(target_dir);
        while (dlen > 1 && target_dir[dlen - 1] == '/') {
            target_dir[--dlen] = '\0';
        }
    }

    /* Derive the library basename. Prefer -o, then the manifest's
     * namespace name (read by re-invoking aetherc to dump the JSON
     * manifest), then the directory's basename as a fallback. The
     * manifest name is what users actually want: `namespace("trading")`
     * gives libtrading.so. */
    char* base_name = NULL;
    if (output_name) {
        base_name = ae_path_printf("%s", output_name);
    } else {
        char* ns_json = NULL;
        char* ns_name = NULL;
        if (aetherc_capture_stdout_whole("--emit-namespace-manifest", manifest_path,
                                         NULL, &ns_json) == 0) {
            ns_name = json_string_field(ns_json, "namespace");
        }
        free(ns_json);
        if (ns_name && ns_name[0]) {
            base_name = ns_name;
        } else {
            free(ns_name);
            /* Fallback: directory basename. */
            /* Both separators: _getcwd() on Windows returns backslashes,
             * and a '/'-only scan took the whole path as the basename
             * ("./libD:\Git\proj.c" was the output it then tried to open). */
            const char* base = target_dir;
            char* cwd = NULL;
            if (strcmp(target_dir, ".") == 0) {
                cwd = ae_getcwd_whole();
                if (cwd) {
                    base = cwd;
                    for (const char* q = cwd; *q; q++)
                        if (*q == '/' || *q == '\\') base = q + 1;
                }
            } else {
                for (const char* q = target_dir; *q; q++)
                    if (*q == '/' || *q == '\\') base = q + 1;
            }
            base_name = ae_path_printf("%s", base);
            free(cwd);
        }
    }

    /* Full output path with lib<base><ext>, anchored under target_dir. */
    char* out_path = ae_path_printf("%s/lib%s%s", target_dir, base_name, lib_ext);

    /* Step 5: build the synthetic .ae as --emit=lib, then re-link with
     * the describe.c stub appended. We piggy-back on the existing
     * pipeline: invoke cmd_build with --emit=lib --extra <describe.c>.
     * cmd_build's output-name override (lib<X>.so) only fires when -o
     * is omitted; we pass an explicit -o that already has the lib<>
     * prefix and the .ext, but cmd_build appends EXE_EXT to the -o
     * value as-is. To make sure no extra extension creeps in, we strip
     * the trailing lib_ext and let cmd_build's lib-mode logic re-add
     * it (or actually, since we pass -o, cmd_build uses the value
     * literally — see cmd_build l.1532). So pass the path WITHOUT
     * the .so/.dylib/.dll suffix and let cmd_build's existing override
     * take effect. */
    char* out_no_ext = ae_path_printf("%s", out_path);
    char* dot = strrchr(out_no_ext, '.');
    if (dot && (strcmp(dot, ".so") == 0 || strcmp(dot, ".dylib") == 0 || strcmp(dot, ".dll") == 0)) {
        *dot = '\0';
    }

    g_emit_lib = true;
    g_emit_exe = false;
    snprintf(g_lib_id_flag, sizeof(g_lib_id_flag), " \"--lib-id=%s\"", base_name);

    char* sub_argv[10];
    int sub_argc = 0;
    sub_argv[sub_argc++] = (char*)concat_path;
    sub_argv[sub_argc++] = (char*)"--emit=lib";
    sub_argv[sub_argc++] = (char*)"--extra";
    sub_argv[sub_argc++] = (char*)describe_c;
    sub_argv[sub_argc++] = (char*)"-o";
    sub_argv[sub_argc++] = out_no_ext;

    g_lib_file_name = out_path;
    int rc = cmd_build(sub_argc, sub_argv);
    g_lib_file_name = NULL;
    if (rc == 0) {
        /* cmd_build with -o uses the value literally with EXE_EXT (empty
         * on POSIX), so the actual file at this point is `out_no_ext`
         * with no extension. Rename to add the proper lib extension. */
        if (path_exists(out_no_ext) && !path_exists(out_path)) {
            if (rename(out_no_ext, out_path) != 0) {
                /* Rename failed; report what's actually there. */
                fprintf(stderr, "Warning: built %s but couldn't rename to %s\n",
                        out_no_ext, out_path);
                printf("Built namespace: %s\n", out_no_ext);
                goto done;
            }
        }
#ifdef __APPLE__
        /* macOS clang bakes the `-o` value into the dylib's install_name
         * at link time (on Linux the soname is g_lib_file_name).
         * Because we pass `-o out_no_ext` to get the base name right and
         * rename afterwards, the library now has install_name equal to
         * the extension-less interim path. Any consumer statically linked
         * against the dylib inherits that broken path as its load-time
         * dependency (e.g. `./libgreet`), which dyld cannot resolve.
         *
         * Rewrite the id to @rpath/<basename> so consumers that pass
         * -Wl,-rpath,<dir> at link time can find the lib regardless of
         * where it was built. */
        {
            const char* base = strrchr(out_path, '/');
            base = base ? base + 1 : out_path;
            /* Whole (#2888): out_path holds up to 2399 bytes, twice here. */
            char* id_cmd = ae_path_printf("install_name_tool -id '@rpath/%s' '%s' 2>/dev/null",
                                          base, out_path);
            if (system(id_cmd) != 0) {
                fprintf(stderr, "Warning: install_name_tool failed on %s; "
                                "consumers may fail to dlopen.\n", out_path);
            }
            free(id_cmd);
            /* Rewriting the id modifies the file, which invalidates the ad-hoc
             * signature ld64 attaches to everything it links on Apple silicon.
             * dyld does not report that as an error: the kernel SIGKILLs the
             * process that dlopens it, with no message, so a host program died
             * on load and the library looked fine on disk. Re-sign after every
             * modification. */
            macos_prepare_binary(out_path);
        }
#endif
        printf("Built namespace: %s\n", out_path);

        /* Step 6: per-language SDK generation. Reads the manifest JSON
         * + the function list, then dispatches to the emitter for each
         * binding target the manifest declared. */
        emit_namespace_bindings(manifest_path, concat_path, out_path, dir);
    }
done:
    free(out_no_ext);
    free(out_path);
    free(base_name);
    free(target_dir);
    return rc;
}

/* `ae build --namespace`. The synthesized .ae, the .c outputs and the
 * describe stub go to a temp workspace of this process's own, removed on
 * every way out of the build, failed or not: it used to be left behind every
 * time, one aether_ns_<pid> directory per build (#2773). One left by an
 * earlier process that had the same pid is cleared first. The path is kept
 * whole: cut short in a fixed buffer, the tree removed was a prefix of it,
 * the temp directory itself when that was 1023 bytes long (#2899 review). */
int cmd_build_namespace(int argc, char** argv) {
    /* In the private temp directory (#3745): a fixed name in the shared one
     * could be made first, or swapped for a symlink, by another user. */
    const char* ptmp = ae_private_temp_dir();
    if (!ptmp) return 1;
    char* tmpdir = ae_path_printf("%s/namespace", ptmp);
    if (!tmpdir) {
        fprintf(stderr, "Error: out of memory for the namespace build's temp directory\n");
        return 1;
    }
    ae_remove_tree(tmpdir);
    mkdirs(tmpdir);
    int rc = build_namespace_in(tmpdir, argc, argv);
    ae_remove_tree(tmpdir);
    free(tmpdir);
    return rc;
}


static int cmd_build(int argc, char** argv) {
    const char* file = NULL;
    const char* output_name = NULL;
    /* 8 KiB, as the extra_sources list merge_toml_extra_sources reads.
     * Needs to fit --extra CLI args plus the full TOML extra_sources
     * concatenated; a list that does not fit is refused. */
    char extra_files[8192] = "";

    const char* target = NULL;
    bool quick = false;

    /* Command-line -D symbols are collected below; the project's own
     * `[build] defines` join them after the walk-up to aether.toml (see
     * load_defines_from_toml), so the manifest is found from a
     * subdirectory too. */
    g_defines_len = 0;
    if (g_defines) g_defines[0] = '\0';

    // Reset emit mode to the default (exe-only) for this build.
    g_emit_exe = true;
    g_emit_lib = false;
    // Reset coverage flag — `ae build --coverage` enables it per-build.
    g_coverage = false;
    g_profile = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_name = argv[++i];
        } else if (strcmp(argv[i], "--bce-lines") == 0) {
            g_bce_lines = true;
        } else if (strcmp(argv[i], "--contract-lines") == 0) {
            g_contract_lines = true;
        } else if (strcmp(argv[i], "--quick") == 0) {
            quick = true;
        } else if (strcmp(argv[i], "--stack-check") == 0) {
            g_stack_check = true;
        } else if (strcmp(argv[i], "--null-check") == 0) {
            g_null_check = true;
        } else if (strcmp(argv[i], "--profile") == 0) {
            /* -O2 -g -fno-omit-frame-pointer: the code that ships, with
             * enough left in the binary for `perf record -g` to attribute
             * it. See g_profile for why neither --quick nor the default
             * serves. */
            g_profile = true;
        } else if (strcmp(argv[i], "--size") == 0) {
            /* -Oz plus -g0 and link-time stripping/GC: the smallest
             * artifact, for shipping rather than debugging. See g_size. */
            g_size = true;
        } else if (strcmp(argv[i], "--trace") == 0) {
            /* #1333: compile message tracing into this binary. The runtime has
             * to be rebuilt from source for it, since a prebuilt libaether.a
             * was compiled without the gate; forcing the from-source path is
             * what makes one flag enough. Run with AETHER_TRACE=<file> to
             * collect. */
            g_trace = true;
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            target = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        } else if (strcmp(argv[i], "--extra") == 0 && i + 1 < argc) {
            if (!extras_append(extra_files, sizeof(extra_files), argv[++i])) {
                fprintf(stderr, "Error: too many --extra files (the list exceeds 8 KiB)\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--override") == 0 && i + 1 < argc) {
            /* #1901 part 2: --override <dep>=<path>, Bazel's
             * --override_repository shape. Leaves no trace in the manifest,
             * which is what "just this once" and "CI proving an unpublished
             * branch" want. The resolver announces every override it applies. */
            ae_dep_override_append(argv[++i]);
        } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            /* Issue #413: same append semantics as `ae run` — see
             * cmd_run's --lib handler for the full rationale.
             * Repeated flags + separator-strings both feed the
             * aetherc-side multi-entry search path. */
            tc_lib_dir_append(argv[++i]);
        } else if (strncmp(argv[i], "-D", 2) == 0) {
            /* -D NAME or -DNAME, forwarded to aetherc, which owns the
             * validation and the reject message. */
            if (ae_define_arg(argc, argv, &i) < 0) return 1;
        } else if (strncmp(argv[i], "--with=", 7) == 0) {
            // Capability opt-ins for --emit=lib. Forwarded verbatim to
            // aetherc; parsing, validation, and the reject messages all
            // happen there to keep the single source of truth.
            strncpy(g_with_caps, argv[i] + 7, sizeof(g_with_caps) - 1);
            g_with_caps[sizeof(g_with_caps) - 1] = '\0';
        } else if (strcmp(argv[i], "--coverage") == 0) {
            // Inject `--coverage` into the gcc invocation so the binary
            // emits .gcda files at runtime and .gcno files alongside .o
            // at build time. The user/test runs the binary, then `gcov`
            // walks the .gcda files and (thanks to PR #352's #line
            // directives) produces .ae.gcov reports attributed back to
            // .ae source. Forces -O0 -g — gcov line attribution is
            // unreliable at -O2 because of inlining and block merging.
            g_coverage = true;
        } else if (strncmp(argv[i], "--export=", 9) == 0) {
            /* Repeatable. Accepts the Aether name (`hs_embed_new`); the
             * aether_ mangling is applied at link time from the catalog, so a
             * caller writes the name it declared, not the C symbol. */
            add_export_sym(argv[i] + 9);
        } else if (strncmp(argv[i], "--exports=", 10) == 0) {
            /* Comma-separated convenience form of the above. */
            char list[8192];
            snprintf(list, sizeof(list), "%s", argv[i] + 10);
            for (char* tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
                while (*tok == ' ') tok++;
                add_export_sym(tok);
            }
        } else if (strncmp(argv[i], "--emit=", 7) == 0) {
            const char* val = argv[i] + 7;
            if (strcmp(val, "exe") == 0) {
                g_emit_exe = true;
                g_emit_lib = false;
            } else if (strcmp(val, "lib") == 0) {
                g_emit_exe = false;
                g_emit_lib = true;
            } else if (strcmp(val, "both") == 0) {
                /* `ae build --emit=both` produces both an executable and
                 * a shared library from a single source. Implementation:
                 * dispatch cmd_build twice — first as --emit=exe, then
                 * as --emit=lib — using a duplicated argv with the flag
                 * rewritten in place. Two gcc calls, yes, but that's
                 * what producing two ELFs from one source genuinely
                 * costs — the .c file content for exe and lib differ
                 * on whether `main` is emitted, so a single gcc call
                 * can't produce both shapes anyway.
                 *
                 * Output paths: when the user passes `-o NAME` we keep
                 * NAME for the exe pass and append the platform lib
                 * extension (`NAME.dylib` / `NAME.so`) for the lib
                 * pass — otherwise the lib pass would overwrite the
                 * exe at the same path. When `-o` is absent both
                 * passes use their defaults (exe = `<src-base>`,
                 * lib = `lib<src-base>.<ext>`) which already differ.
                 *
                 * If the exe pass fails the lib pass is skipped and
                 * the exe's exit code is returned so the user sees
                 * the precise error.
                 *
                 * This works under --target too (#1648). It used to be
                 * rejected there on the grounds that "the cross path links
                 * once and cannot produce both artifacts from one
                 * invocation" -- but this path never asks it to. It runs
                 * cmd_build TWICE, each pass an ordinary --emit=exe or
                 * --emit=lib build with its own link, and both of those
                 * work cross. The rejection was answering a design this
                 * code does not have.
                 *
                 * What cross does change is the library's NAME. The
                 * extension below used to come from #ifdef __APPLE__ /
                 * _WIN32 -- the HOST -- so a Linux .so built from Windows
                 * would have been called NAME.dll. It follows the target
                 * now, which is also what the lib pass itself does when it
                 * names a DLL. */
                /* Both spellings cmd_build accepts: `--target=X` and
                 * `--target X`. Reading only the first named a library built
                 * with the second after the host. */
                const char* both_target = NULL;
                for (int j = 0; j < argc; j++) {
                    const char* tv = NULL;
                    if (strncmp(argv[j], "--target=", 9) == 0) tv = argv[j] + 9;
                    else if (strcmp(argv[j], "--target") == 0 && j + 1 < argc) tv = argv[j + 1];
                    if (tv && strcmp(tv, "native") != 0) both_target = tv;
                }
                int o_idx = -1;
                for (int j = 0; j < argc - 1; j++) {
                    if (strcmp(argv[j], "-o") == 0) { o_idx = j + 1; break; }
                }
                char lib_out_buf[1024] = {0};
                char* lib_out_override = NULL;
                if (o_idx > 0) {
                    const char* lib_ext = shared_lib_ext_for(both_target);
                    /* The two passes must never write the same path. For
                     * every target but one, NAME<libext> is already distinct
                     * from anything the exe pass writes. The exception is the
                     * Emscripten `wasm` target, where the executable AND the
                     * library are each a .js + .wasm pair named from the
                     * stem: NAME.wasm for the library would overwrite the
                     * module the executable's NAME.js loads. There the
                     * library gets the stem libNAME -- the `lib` prefix every
                     * unnamed library already takes -- and emits libNAME.js
                     * + libNAME.wasm beside NAME.js + NAME.wasm. */
                    if (both_target && strcmp(both_target, "wasm") == 0) {
                        const char* o = argv[o_idx];
                        const char* sep = o;
                        for (const char* q = o; *q; q++)
                            if (*q == '/' || *q == '\\') sep = q + 1;
                        snprintf(lib_out_buf, sizeof(lib_out_buf), "%.*slib%s",
                                 (int)(sep - o), o, sep);
                    } else {
                        snprintf(lib_out_buf, sizeof(lib_out_buf), "%s%s",
                                 argv[o_idx], lib_ext);
                    }
                    lib_out_override = lib_out_buf;
                }
                char** dup_exe = (char**)malloc(sizeof(char*) * (size_t)argc);
                char** dup_lib = (char**)malloc(sizeof(char*) * (size_t)argc);
                if (!dup_exe || !dup_lib) {
                    fprintf(stderr, "Error: out of memory dispatching --emit=both\n");
                    free(dup_exe); free(dup_lib);
                    return 1;
                }
                for (int j = 0; j < argc; j++) {
                    if (j == i) {
                        dup_exe[j] = (char*)"--emit=exe";
                        dup_lib[j] = (char*)"--emit=lib";
                    } else if (j == o_idx && lib_out_override) {
                        dup_exe[j] = argv[j];
                        dup_lib[j] = lib_out_override;
                    } else {
                        dup_exe[j] = argv[j];
                        dup_lib[j] = argv[j];
                    }
                }
                int rc_exe = cmd_build(argc, dup_exe);
                /* The exe pass may have entered the project (a walk-up, or a
                 * named directory, #3181); the library pass reads the same
                 * arguments, typed where the user stands, so it starts there
                 * too and enters the project itself. */
                if (g_entered_from[0]) {
                    if (chdir(g_entered_from) != 0) {
                        fprintf(stderr, "Error: cannot return to '%s': %s\n",
                                g_entered_from, strerror(errno));
                        free(dup_exe); free(dup_lib);
                        return 1;
                    }
                    g_entered_from[0] = '\0';
                    g_walkup_sub[0] = '\0';
                    g_manifest_located = 0;
                    ae_unset_env("AETHER_DISPLAY_FROM");
                }
                int rc_lib = (rc_exe == 0) ? cmd_build(argc, dup_lib) : 0;
                free(dup_exe); free(dup_lib);
                if (rc_exe != 0) return rc_exe;
                return rc_lib;
            } else if (strcmp(val, "obj") == 0) {
                /* #1243: lib-style codegen (no `main`, callable from C), then
                 * compile the generated C to an object and stop. */
                g_emit_exe = false;
                g_emit_lib = true;
                g_emit_obj = true;
            } else if (strcmp(val, "staticlib") == 0) {
                /* Same lib-style codegen as --emit=lib (no `main`, the
                 * aether_<name> catalog exported), but archived instead of
                 * linked. See g_emit_staticlib for why iOS needs this. */
                g_emit_exe = false;
                g_emit_lib = true;
                g_emit_staticlib = true;
            } else if (strcmp(val, "csrc") == 0) {
                /* #996: --emit=csrc — emit the portable generated C + a catalog
                 * header, and STOP (no gcc). Uses --emit=lib codegen (same
                 * aether_<name> catalog). g_emit_csrc makes the build path skip
                 * the compile/link step and derive the .c/.h output paths. */
                g_emit_exe = false;
                g_emit_lib = true;
                g_emit_csrc = true;
            } else {
                fprintf(stderr, "Error: --emit must be one of: exe, lib, staticlib, both, obj, csrc (got '%s')\n", val);
                return 1;
            }
        } else if (strcmp(argv[i], "--shared-runtime") == 0) {
            // #2297: link against the shared runtime.
            g_shared_runtime = true;
        } else if (strncmp(argv[i], "--units=", 8) == 0) {
            // #4174: compile the generated C as this many units, in parallel.
            const char* val = argv[i] + 8;
            char* end = NULL;
            long n = strcmp(val, "auto") == 0 ? auto_units() : strtol(val, &end, 10);
            if ((end && (!isdigit((unsigned char)*val) || *end)) || n < 1 || n > C_UNITS_MAX) {
                fprintf(stderr, "Error: --units takes auto or a number from 1 to %d (got '%s')\n",
                        C_UNITS_MAX, val);
                return 1;
            }
            g_units = (int)n;
        } else if (strncmp(argv[i], "--jobs=", 7) == 0) {
            // #4302: each C compiler has memory of its own, so how many run
            // at once is a matter of memory as well as of processors.
            const char* val = argv[i] + 7;
            char* end = NULL;
            long n = strtol(val, &end, 10);
            if (!isdigit((unsigned char)*val) || *end || n < 1 || n > C_UNITS_MAX) {
                fprintf(stderr, "Error: --jobs takes a number from 1 to %d (got '%s')\n",
                        C_UNITS_MAX, val);
                return 1;
            }
            g_jobs = (int)n;
        } else if (strcmp(argv[i], "--package") == 0 && i + 1 < argc) {
            // #2297: build every module of a package into one library.
            // Whole or refused (#2862): cut, it named another package.
            if (ae_sprintf(g_build_package, sizeof(g_build_package), "%s", argv[++i]) != 0) {
                fprintf(stderr, "Error: --package: the package name is longer than %zu bytes\n",
                        sizeof(g_build_package) - 1);
                return 1;
            }
        } else if (strcmp(argv[i], "--namespace") == 0 && i + 1 < argc) {
            // Handled in a dedicated function defined above.
            return cmd_build_namespace(argc, argv);
        } else if (argv[i][0] != '-') {
            file = argv[i];
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            /* Consumed by the global pre-dispatch parse, seen again here.
             * -h and --help never get this far: main() answers them before
             * any command runs (#2753). */
        } else {
            /* An unrecognised flag used to be dropped silently, so a typo
               (`--targt=x86_64-linux`, `--emit-c`) built something other than
               what was asked for and reported success. */
            fprintf(stderr, "Error: Unknown option '%s' for `ae build`.\n", argv[i]);
            fprintf(stderr, "Run `ae build --help` to list the options.\n");
            return 1;
        }
    }

    // aether.toml walk-up: if cwd has no toml but an ancestor does,
    // chdir there so [[bin]] / extra_sources / cflags resolution
    // works the same as if the user had run `ae build` from the
    // project root. Closes #280 (2).
    //
    // #3181: a directory named on the command line is the project, and the
    // build enters it the same way, so `ae build app/` resolves app/'s
    // lib/ and src/ and reads app/aether.toml as `ae build` typed in app/
    // does. It compiled from the caller's directory before, with only the
    // source pointed into app/.
    if (file && dir_exists(file)) {
        const char* named = file;
        char* probe = ae_path_printf("%s/src/main.ae", named);
        int has_main = path_exists(probe);
        free(probe);
        if (!has_main) {
            char* toml_path = ae_path_printf("%s/aether.toml", named);
            if (path_exists(toml_path))
                fprintf(stderr, "Error: No src/main.ae found in %s\n", named);
            else
                fprintf(stderr, "Error: '%s' is not an Aether project directory\n", named);
            free(toml_path);
            return 1;
        }
        if (enter_named_project(named) < 0) return 1;
        file = "src/main.ae";
    } else {
        find_and_chdir_to_aether_toml(&file);
    }
    if (g_entered_from[0]) {
        /* The other paths the user typed relative to where they stood: the
         * --extra files (each entry, quoted ones included), the -o output
         * and the --lib directories. `cc -o` and `go build -o` name a path
         * relative to the invocation directory, and so does this. */
        if (extra_files[0]) {
            char rebased[8192] = "";
            const char* cursor = extra_files;
            char tok[2048];
            while (extras_next(&cursor, tok, sizeof(tok)))
                extras_append(rebased, sizeof(rebased), walkup_rebase(tok));
            snprintf(extra_files, sizeof(extra_files), "%s", rebased);
        }
        if (output_name) output_name = walkup_rebase(output_name);
        rebase_typed_lib_dirs();
    }

    /* #1901: resolve [dependencies] AFTER the walk-up, not with the other
     * flag handling. `ae build sub/thing.ae` from a subdirectory chdirs to
     * the project root here; resolving before that would read no manifest
     * (or the wrong one) and silently produce an empty search path. */
    if (ae_resolve_dependencies() < 0) return 1;
    /* The project's `[build] defines`, for the same reason: read before the
     * walk-up they were found only from the project root, so the same
     * `ae build src/app.ae` compiled a different program from `src/`. */
    load_defines_from_toml();
    /* #3842: the C compiler's `--version`, part of the cache key, runs from
     * here while ae resolves the program and walks its trees. */
    cache_ccid_start();

    // Read target from aether.toml if not specified on CLI
    if (!target && path_exists("aether.toml")) {
        static char toml_target[64];
        TomlDocument* doc = toml_parse_file("aether.toml");
        if (doc) {
            const char* val = toml_get_value(doc, "build", "target");
            if (val && strcmp(val, "native") != 0) {
                strncpy(toml_target, val, sizeof(toml_target) - 1);
                toml_target[sizeof(toml_target) - 1] = '\0';
                target = toml_target;
            }
            toml_free_document(doc);
        }
    }

    // Validate target. Beyond native/wasm, a cross triple routes the
    // build through the zig cc backend (#1105).
    const char* ztriple = cross_target_to_zig(target);
    g_build_target = target;
    if (target && strcmp(target, "wasm") != 0 && strcmp(target, "native") != 0 && !ztriple) {
        fprintf(stderr, "Error: Unknown target '%s'.\n", target);
        fprintf(stderr, "Valid targets: native, wasm (Emscripten), or a cross triple "
                        "(aarch64-macos, x86_64-macos, aarch64-linux, x86_64-linux, "
                        "aarch64-linux-musl, x86_64-linux-musl, "
                        "riscv64-linux-musl, loongarch64-linux-musl, "
                        "aarch64-freebsd, x86_64-freebsd, aarch64-linux-android, x86_64-windows, "
                        "aarch64-windows, wasm32-wasi, aarch64-ios, "
                        "aarch64-ios-simulator, x86_64-ios-simulator, "
                        "aarch64-ios-macabi, x86_64-ios-macabi).\n");
        return 1;
    }
    int is_wasm = target && strcmp(target, "wasm") == 0;
    /* Both wasm backends need the catalog for --emit=lib: it is where the
     * default export set comes from. The zig path sets this too, further
     * down, once its triple is resolved. */
    if (is_wasm && g_emit_lib && !g_emit_csrc && !g_emit_obj) {
        g_wasm_lib_wants_catalog = true;
    }
    int is_cross = ztriple != NULL;

    /* --emit=staticlib is implemented on the cross path only: it archives the
     * per-target runtime objects that path already builds. The native build
     * links against a prebuilt libaether.a instead of compiling one, so there
     * is no equivalent object set to archive here. Rejecting is the honest
     * answer — falling through would emit a .so under a .a name. */
    if (g_emit_staticlib && !is_cross) {
        fprintf(stderr,
            "Error: --emit=staticlib requires a cross target (e.g. "
            "--target=aarch64-ios).\n"
            "  For a native static library, link your objects against the "
            "installed libaether.a — see `ae cflags`.\n");
        return 1;
    }

    /* #3481: a cross-built library links the target's runtime into itself
     * (it has no shared runtime to link), and on ELF keeps it -Bsymbolic.
     * Its catalog would say the runtime is shared while it runs on its own,
     * and the importer would skip the refusal of what needs one runtime. */
    if (is_cross && g_emit_lib && g_shared_runtime && !g_emit_csrc && !g_emit_obj) {
        fprintf(stderr,
            "Error: --shared-runtime is not available with --target: a cross-built "
            "library carries the target's runtime.\n"
            "  Build it on the target with `ae build --emit=lib --shared-runtime`, "
            "or leave the flag out for a library with a runtime of its own.\n");
        return 1;
    }

    if (g_units > 1) {
        /* Units are linked together here, by the native build. */
        const char* with = is_cross || is_wasm ? "--target" : g_emit_obj ? "--emit=obj"
                         : g_emit_csrc ? "--emit=csrc" : g_coverage ? "--coverage" : NULL;
        if (with) {
            fprintf(stderr, "Error: --units is not available with %s.\n", with);
            return 1;
        }
        snprintf(g_units_flag, sizeof(g_units_flag), " --units=%d", g_units);
    }

    /* #2297: --package <pkg> builds the package's modules into one library:
     * an entry that imports each of them is synthesized, and aetherc is
     * told which modules are the package. */
    static char package_entry[1200];
    if (g_build_package[0]) {
        if (!g_emit_lib || g_emit_exe) {
            fprintf(stderr, "Error: --package builds a library; add --emit=lib.\n");
            return 1;
        }
        if (file) {
            fprintf(stderr, "Error: --package %s builds the package's modules; give no source file "
                            "(got '%s').\n", g_build_package, file);
            return 1;
        }
        if (ae_package_entry(g_build_package, package_entry, sizeof(package_entry)) != 0) return 1;
        file = package_entry;
        snprintf(g_lib_package_flag, sizeof(g_lib_package_flag),
                 " --lib-package=%s", g_build_package);
    }

    // Resolve directory argument (e.g. "." or "myproject/") to src/main.ae
    if (file && dir_exists(file)) {
        /* Whole, whatever the directory's length (#2862): cut, the probe
         * looked for another file. Kept for the rest of the run, as the
         * static buffer was: `file` names it from here on. */
        char* resolved_build_file = ae_path_printf("%s/src/main.ae", file);
        if (path_exists(resolved_build_file)) {
            file = resolved_build_file;
        } else {
            char* toml_path = ae_path_printf("%s/aether.toml", file);
            if (path_exists(toml_path))
                fprintf(stderr, "Error: No src/main.ae found in %s\n", file);
            else
                fprintf(stderr, "Error: '%s' is not an Aether project directory\n", file);
            free(toml_path);
            free(resolved_build_file);
            return 1;
        }
    }

    // Project mode
    if (!file && path_exists("aether.toml")) {
        if (path_exists("src/main.ae"))
            file = "src/main.ae";
        else {
            fprintf(stderr, "Error: aether.toml found but src/main.ae is missing.\n");
            fprintf(stderr, "Create src/main.ae or specify a file: ae build <file.ae>\n");
            return 1;
        }
    }

    if (!file) {
        fprintf(stderr, "Error: No input file specified.\n");
        build_usage(stderr);
        return 1;
    }

    // [[bin]] name → path resolution. If the positional argument
    // doesn't exist as a file but matches the `name = "..."` of a
    // [[bin]] entry in aether.toml, treat it as that bin's path.
    // Cargo's rule: `cargo build --bin foo` requires the name; we
    // accept it as a positional for shorter typing. Closes #280 (1).
    static char bin_resolved_path[1024];
    if (!path_exists(file)) {
        if (find_bin_path_by_name(file, bin_resolved_path, sizeof(bin_resolved_path))) {
            file = bin_resolved_path;
        }
    }

    if (!path_exists(file)) {
        fprintf(stderr, "Error: File not found: %s\n", file);
        return 1;
    }

    const char* base = get_basename(file);
    char c_file[2048], exe_file[2048], cmd[AE_CMD_BUF];

    /* The executable extension for THIS build's target. EXE_EXT is the
     * host's, so on a Windows host a Linux binary built with --target came
     * out as `app.exe`: named for the machine that built it rather than the
     * one it runs on. (#1648) */
    const char* exe_ext = exe_ext_for(is_cross ? target : NULL);

    if (output_name) {
        // Explicit -o: use the path as-is
        snprintf(c_file, sizeof(c_file), "%s.c", output_name);
        /* ...but only add EXE_EXT if the caller has not already written it.
         * `ae build -o foo.exe x.ae` produced `foo.exe.exe` on Windows: the
         * name is used as-is except for this append, which did not look at
         * what it was appending to. The Windows CROSS path below has always
         * guarded exactly this ("append .exe if it's not already there"); the
         * native path never did, so the bug only showed when building ON
         * Windows -- where naming the output `.exe` is the natural thing to
         * do. Case-insensitive because Windows paths are.
         *
         * EXE_EXT is "" on POSIX, so ext_len is 0, the guard is skipped and
         * this stays byte-for-byte the old behaviour everywhere else. */
        const size_t ext_len = strlen(exe_ext);
        const size_t out_len = strlen(output_name);
        if (g_emit_lib && !g_emit_exe) {
            /* A library, an object or emitted C is not an executable: the
             * name is honoured as written. Appending EXE_EXT here gave a
             * native Windows `--emit=lib -o libfoo.dll` the name
             * `libfoo.dll.exe` — a PE DLL nothing will load — the same
             * mistake the cross path fixed for `--target=*-windows` (#1648).
             * A shared library named without an extension gets `.dll`, as
             * the unnamed output does. */
            snprintf(exe_file, sizeof(exe_file), "%s", output_name);
#ifdef _WIN32
            /* Native only: a cross target names its own artifact below
             * (`.dll` for *-windows, `.wasm` as given for wasm32-*). */
            if (!is_cross && !g_emit_obj && !g_emit_staticlib && !g_emit_csrc && !is_wasm &&
                (out_len < 4 || strcasecmp(output_name + out_len - 4, ".dll") != 0)) {
                strncat(exe_file, ".dll", sizeof(exe_file) - strlen(exe_file) - 1);
            }
#endif
        } else if (ext_len > 0 && out_len >= ext_len &&
            strcasecmp(output_name + out_len - ext_len, exe_ext) == 0) {
            snprintf(exe_file, sizeof(exe_file), "%s", output_name);
        } else {
            snprintf(exe_file, sizeof(exe_file), "%s%s", output_name, exe_ext);
        }
        /* datastar#9: create the parent directory, as `cc -o`, `go build -o`
         * and `cargo --target-dir` all effectively do. Without this,
         * `ae build -o target/foo x.ae` failed with "Error opening output
         * file: No such file or directory" -- a message naming neither the
         * path nor the missing directory, and reporting a `.c` the user never
         * asked for (the intermediate), so the first guess is a compiler bug
         * rather than a missing mkdir. */
        {
            char odir[2048];
            snprintf(odir, sizeof(odir), "%s", output_name);
            char* cut = strrchr(odir, '/');
#ifdef _WIN32
            char* bcut = strrchr(odir, '\\');
            if (!cut || (bcut && bcut > cut)) cut = bcut;
#endif
            if (cut && cut != odir) { *cut = '\0'; mkdirs(odir); }
        }
    } else if (path_exists("aether.toml")) {
        // Project mode: output to target/
        mkdirs("target");
        snprintf(c_file, sizeof(c_file), "target/%s.c", base);
        snprintf(exe_file, sizeof(exe_file), "target/%s%s", base, exe_ext);
    } else if (tc.dev_mode) {
        snprintf(c_file, sizeof(c_file), "%s/build/%s.c", tc.root, base);
        snprintf(exe_file, sizeof(exe_file), "%s/build/%s%s", tc.root, base, exe_ext);
    } else {
        snprintf(c_file, sizeof(c_file), "%s.c", base);
        snprintf(exe_file, sizeof(exe_file), "%s%s", base, exe_ext);
    }

    /* The generated C is an intermediate, and the name chosen above (beside
     * the output: `<base>.c` in the current directory, or `<-o>.c`) is the
     * name a user's own C file is likely to have. `ae build y.ae` beside a
     * y.c of the user's wrote the generated C over it and then removed it;
     * `-o x` beside an `@source("x.c")` did the same to the bridge source.
     * output_clobbers_input only guards the .ae and --extra inputs. So the
     * intermediate goes to the temp directory, named for this process.
     * Two builds keep the old place, because there the .c is wanted:
     * --emit=csrc (the .c is the artifact) and AE_KEEP_C=1 (kept beside the
     * output for a look, #2885). nominal_c keeps the old name for what is
     * derived from it (the object file of --emit=obj). */
    char nominal_c[2048];
    snprintf(nominal_c, sizeof(nominal_c), "%s", c_file);
    if (!g_emit_csrc && !keep_generated_c()) {
        char cname[600];
        snprintf(cname, sizeof(cname), "build_%s.c", base);
        if (!ae_private_temp_path(c_file, sizeof(c_file), cname)) return 1;   /* #3745 */
    }

    // Override output extension for wasm target
    if (is_wasm) {
        // Replace .exe or binary with .js (emcc produces .js + .wasm pair)
        char* dot = strrchr(exe_file, '.');
        if (dot && strcmp(dot, EXE_EXT) == 0) {
            strcpy(dot, ".js");
        } else {
            strncat(exe_file, ".js", sizeof(exe_file) - strlen(exe_file) - 1);
        }
        /* An unnamed Emscripten LIBRARY is lib<base>.js + lib<base>.wasm, as
         * an unnamed library is lib<base><ext> on every other target (#1648).
         * Named <base>.js it was the executable's name exactly, so
         * `--emit=both` with no -o wrote the library over the executable. */
        if (g_emit_lib && !g_emit_exe && !output_name && !g_emit_obj &&
            !g_emit_csrc && !g_emit_staticlib) {
            char* sep = exe_file;
            for (char* q = exe_file; *q; q++)
                if (*q == '/' || *q == '\\') sep = q + 1;
            char renamed[2048];
            snprintf(renamed, sizeof(renamed), "%.*slib%s",
                     (int)(sep - exe_file), exe_file, sep);
            snprintf(exe_file, sizeof(exe_file), "%s", renamed);
        }
    }

    // Windows cross target: ensure the output ends in .exe. On the Linux/macOS
    // cross-host EXE_EXT is empty, so `-o foo` would produce an extensionless
    // file for a Windows target — append .exe if it's not already there so the
    // artifact is named the way Windows (and the user) expects.
    if (ztriple && strstr(ztriple, "windows") && !g_emit_lib) {
        size_t el = strlen(exe_file);
        if (el < 4 || strcasecmp(exe_file + el - 4, ".exe") != 0) {
            strncat(exe_file, ".exe", sizeof(exe_file) - el - 1);
        }
    }
    /* ...but a cross --emit=lib for Windows is a DLL, not an executable
     * (#1648): appending .exe there produced `foo.dll.exe`, a valid PE
     * DLL under a name nothing will load. Give it .dll when the caller
     * has not already named it.
     *
     * Only for the SHARED library. --emit=staticlib and --emit=obj reuse
     * the lib codegen, so they set g_emit_lib too, and this used to fire
     * for them: `--emit=staticlib -o libgreet.a` for a Windows target
     * wrote a correct `!<arch>` archive named `libgreet.a.dll`, which no
     * linker looks for and which the caller's own `-o` did not ask for. */
    if (ztriple && strstr(ztriple, "windows") && g_emit_lib && !g_emit_exe &&
        !g_emit_staticlib && !g_emit_obj && !g_emit_csrc) {
        size_t el = strlen(exe_file);
        if (el < 4 || strcasecmp(exe_file + el - 4, ".dll") != 0) {
            strncat(exe_file, ".dll", sizeof(exe_file) - el - 1);
        }
    }

    // Override output name for --emit=lib: swap <name> for lib<name>.so
    // (or .dylib on macOS). Only applies when the user didn't supply -o
    // with an explicit name; if they did, we honor their choice.
    // --emit=obj shares the lib codegen but produces a `.o`, not a shared
    // library, so the lib prefix and extension do not apply to it.
    if (g_emit_lib && !g_emit_exe && !is_wasm && !output_name && !g_emit_obj) {
        /* A static archive is ".a" for every target this path serves, so it
         * overrides the host-conditional shared-library extension below —
         * which describes the HOST, and would name a cross-built iOS archive
         * after whatever machine happened to build it. */
        const char* lib_ext = shared_lib_ext_for(is_cross ? target : NULL);
        if (g_emit_staticlib) lib_ext = ".a";
        // Find the basename portion in exe_file and insert "lib" prefix.
        // Strategy: walk back from the end to the last separator, copy the
        // prefix, append "lib", then the basename with its extension swapped.
        char buf[2048];
        const char* last_sep = exe_file;
        for (const char* p = exe_file; *p; p++) {
            if (*p == '/' || *p == '\\') last_sep = p + 1;
        }
        size_t prefix_len = (size_t)(last_sep - exe_file);
        if (prefix_len >= sizeof(buf)) prefix_len = sizeof(buf) - 1;
        memcpy(buf, exe_file, prefix_len);
        buf[prefix_len] = '\0';
        /* The library's name is lib<stem><ext>, from the SOURCE's stem --
         * not from exe_file's basename, which the executable rules above may
         * already have given an `.exe` (host) or a `.dll` (Windows target):
         * editing that produced `libapp.dll.so` for a Windows library built
         * on Linux. */
        char basename_noext[512];
        strncpy(basename_noext, base, sizeof(basename_noext) - 1);
        basename_noext[sizeof(basename_noext) - 1] = '\0';
        // Stage through a wider scratch buffer so gcc -Wformat-truncation
        // sees enough room for the worst-case prefix + "lib" + basename +
        // lib_ext concatenation; we then copy back into exe_file's
        // existing 2048-byte slot.
        char composed[3072];
        snprintf(composed, sizeof(composed), "%slib%s%s", buf, basename_noext, lib_ext);
        strncpy(exe_file, composed, sizeof(exe_file) - 1);
        exe_file[sizeof(exe_file) - 1] = '\0';
    }

    if (output_clobbers_input(c_file, exe_file, file, extra_files)) return 1;

    // Pre-flight: verify emcc for wasm target before starting compilation
    if (is_wasm && run_cmd_quiet("emcc --version") != 0) {
        fprintf(stderr, "Error: Emscripten (emcc) not found on PATH.\n");
        fprintf(stderr, "Install: https://emscripten.org/docs/getting_started/downloads.html\n");
        fprintf(stderr, "  git clone https://github.com/emscripten-core/emsdk.git\n");
        fprintf(stderr, "  cd emsdk && ./emsdk install latest && ./emsdk activate latest\n");
        fprintf(stderr, "  source ./emsdk_env.sh\n");
        return 1;
    }

    // Binary-import prepass: synthesize interface stubs for any
    // `import foo` resolving to a precompiled libfoo.so, link it in. Before
    // the cache check (#2297): the libraries it finds, and whether one of
    // them links the shared runtime, are part of the cache key; and before
    // the cross pre-flight, which reads the program's imports.
    if (!prepare_binary_imports(file)) return 1;

    // Pre-flight for cross builds: zig provides the backend compiler +
    // target libc/linker, and the program must be dependency-free (PR 1).
    if (is_cross) {
        // Apple targets (iOS) are driven by Xcode/xcrun rather than zig;
        // the checks below fork on this.
        int is_apple_target = cross_target_uses_xcode(ztriple);
        // Cross builds produce executables or portable C source. --emit=lib /
        // --emit=both / --emit=obj would emit library-shaped C (no main) and
        // then LINK it, which the executable link rejects. Reject those up
        // front, like unknown targets.
        //
        // --emit=csrc and --emit=obj are deliberately allowed through
        // (#1648). Both set g_emit_lib for their codegen shape (the same
        // aether_<name> catalog as --emit=lib), but NEITHER LINKS: csrc
        // returns as soon as the .c/.h/catalog are written, and obj stops at
        // `zig cc -c`. The "executable link rejects it" rationale therefore
        // does not apply to either — there is no link to reject anything.
        //
        // They differ in what they produce, which is why csrc needs no zig
        // and obj does: csrc emits portable SOURCE (target-neutral, compiled
        // later by the consumer), while obj emits a target-FORMAT object
        // (real machine code for the triple), so it genuinely needs the cross
        // toolchain.
        //
        // The emitted C is target-NEUTRAL, not target-parameterised: platform
        // selection stays in #if __linux__ / __APPLE__ / __wasi__ and is
        // resolved by the consumer's own compiler, which defines those macros
        // for whatever target it builds. That is what makes csrc the
        // cross-linkable-lib path that needs no cross-link support — the
        // consumer compiles the .so/.a/.wasm themselves. --target therefore
        // does not change the bytes emitted; it is accepted so one command
        // line works for both native and cross consumers.
        /* wasm32-wasi supports a full executable link as of #1655.
         *
         * The previous gate here blamed multicore_scheduler.c's
         * `_Static_assert(sizeof(Mailbox) % 8 == 0, ...)` for failing on 32-bit
         * targets. #1652 fixed that assertion, and the reason was never the
         * whole story anyway: the real blocker is THREADING. wasi has no usable
         * threads, and zig's wasi-libc resolves pthread_create to a stub that
         * returns EAGAIN rather than leaving the symbol undefined — so a
         * threaded build links, starts, prints "Failed to create scheduler
         * thread", and then spins forever on scheduler_start()'s readiness
         * barrier. A silent hang, with no link error to catch it.
         *
         * run_cross_build now selects the cooperative scheduler for wasi (the
         * same substitution the Emscripten backend makes) and the __wasi__ arm
         * in aether_optimization_config.h turns the threaded path off, so the
         * pthread_create call site is never reached. Nothing to reject.
         *
         * wasm32-freestanding is not a target here (it has no libc, so the
         * generated C cannot compile at all) — see cross_target_to_zig. */
        // --emit=lib/--emit=both link, so they are rejected on the zig
        // targets. Apple targets DO support them: the link there produces a
        // Mach-O dylib, which is the primary iOS use case (an iOS app is built
        // by Xcode, so Aether's job is to hand it a loadable library rather
        // than a standalone binary iOS would not let you run anyway).
        /* wasm joins Apple in supporting --emit=lib: the link is the same
         * shape one target over — --no-entry plus an export list instead of
         * -dynamiclib plus an install_name. The runtime assembly is already
         * correct for wasm (cross_use_coop_scheduler swaps the multicore
         * scheduler out), so nothing new about wasm has to be invented; this
         * mode just needed un-gating and the wasm link flags. */
        bool is_wasm_lib_target = strstr(ztriple, "wasm") != NULL;
        if (is_wasm_lib_target && g_emit_lib && !g_emit_csrc && !g_emit_obj) {
            g_wasm_lib_wants_catalog = true;
        }
        /* --emit=lib now works for every supported triple (#1648): zig cc
         * links a shared object for a target as readily as it links an
         * executable, and the runtime + stdlib are already
         * compiled-from-source FOR that target on the exe path, so
         * producing `-shared` output instead of an exe is the whole
         * increment. Apple (#1385) and wasm (#1676) got there first with
         * their own link flags; ELF and PE now use -shared -fPIC.
         *
         * --emit=both never arrives here with both flags set: the argument
         * parser re-dispatches it as one --emit=exe build and one
         * --emit=lib build, each of which is an ordinary cross build. */
        /* --emit=csrc never invokes the cross toolchain at all: it emits
         * portable C and stops, so requiring zig (or Xcode) would invent a
         * dependency the build does not have — and would block the very case
         * csrc exists to serve, emitting portable C on a machine with no cross
         * toolchain. Every other mode (exe, and --emit=obj's `cc -c`) needs it. */
        if (is_apple_target) {
            /* The Apple SDKs are Xcode-licensed and not redistributable, so
             * there is no bundled-toolchain path here: the host must be a Mac
             * with Xcode. Checking xcrun up front turns "no iOS SDK" into one
             * clear message rather than a wall of missing-header errors. */
#ifndef __APPLE__
            if (!g_emit_csrc) {
                fprintf(stderr,
                    "Error: --target=%s requires a macOS host with Xcode installed "
                    "(the iOS SDK is not redistributable, so it cannot be bundled).\n", target);
                return 1;
            }
#else
            if (!g_emit_csrc && run_cmd_quiet("xcrun --version") != 0) {
                fprintf(stderr, "Error: xcrun not found (required to cross-compile for %s).\n",
                        target);
                fprintf(stderr, "Install Xcode, then: sudo xcode-select -s /Applications/Xcode.app/Contents/Developer\n");
                return 1;
            }
#endif
        } else if (!g_emit_csrc && run_cmd_quiet("zig version") != 0) {
            fprintf(stderr, "Error: zig not found on PATH (required to cross-compile for %s).\n",
                    target);
            fprintf(stderr, "Install zig 0.16.0+: https://ziglang.org/download/  (macOS: brew install zig)\n");
            return 1;
        }
        char mod[64];
        if (cross_uses_unsupported_module(file, mod, sizeof(mod))) {
            const char* xsr = getenv("CROSSBUILD_SYSROOT");
            if (xsr && *xsr) {
                /* A sysroot is staged: the ae_cross probe links + compiles the
                 * real path for whichever Tier-2 libs it actually contains, so
                 * we can't promise all features work (the sysroot may be a
                 * subset) but we must NOT claim they're all unavailable. */
                fprintf(stderr,
                    "Note: '%s' uses %s. CROSSBUILD_SYSROOT is set, so each of OpenSSL /\n"
                    "zlib / nghttp2 / PCRE2 that the sysroot actually stages is compiled\n"
                    "and linked for real on %s; any it does not stage reports unavailable\n"
                    "at runtime (except regex, whose vendored engine always works). Building.\n",
                    file, mod, target);
            } else {
                /* No sysroot: openssl/zlib/nghttp2-backed features stub out.
                 * NOT listed: HMAC (std.cryptography's HMAC is pure-Aether and
                 * works regardless) and regex (the vendored pcre2 engine
                 * (#1389) compiles for every target, so std.regex never
                 * triggers this warning at all — see
                 * cross_uses_unsupported_module). */
                fprintf(stderr,
                    "Note: '%s' uses %s. Without a CROSSBUILD_SYSROOT, cross binaries link\n"
                    "no OpenSSL / zlib / nghttp2, so features needing them (OpenSSL TLS,\n"
                    "SHA/MD hashing, base64, compression, HTTP/2) report errors at\n"
                    "runtime on %s. HMAC (pure-Aether), regex (vendored engine) and plain\n"
                    "sockets still work, and std.http.client does HTTPS through the\n"
                    "pure-Aether TLS 1.3 client when the program imports\n"
                    "std.cryptography.tls13_client. Stage a sysroot (aether-crossbuild) and\n"
                    "set CROSSBUILD_SYSROOT to link the rest for real. Building anyway.\n",
                    file, mod, target);
            }
        }
    }

    // Merge toml [[bin]] extra_sources into extra_files BEFORE the cache
    // check so an FFI shim edit invalidates the cached exe (extras
    // content is part of the cache key).
    if (!merge_toml_extra_sources(file, extra_files, sizeof(extra_files))) return 1;

    // --- Build cache ---
    // Cache native --emit=exe builds only. wasm uses a different toolchain
    // (emcc emits .js + .wasm) and --emit=lib produces a different artefact
    // type; both deserve their own cache shape later. --namespace mode
    // produces SDKs in subdirectories, also out of scope.
    /* --coverage is never cacheable. The instrumented binary has the ABSOLUTE
     * path of its .gcno baked in at compile time and writes the matching .gcda
     * beside it, so a cached coverage binary reused from another directory
     * silently deposits its results back where it was first compiled, leaving
     * the caller with a binary that ran and no data next to it. */
    bool cache_eligible = !is_wasm && !is_cross && g_emit_exe && !g_emit_lib &&
                          !g_coverage && !g_bce_lines && !g_contract_lines;
    /* A build before this one in the same command that failed left these. */
    cache_manifest_drop();
    g_emit_deps_path[0] = '\0';
    char cached_exe[1024] = "";
    unsigned long long cache_key = 0;
    /* Outlives the cache check: the key is computed again once aetherc has
     * written the depfile (#2500), from the same salt. */
    const char* build_key_salt = NULL;
    if (cache_eligible) {
        /* #1333: the salt distinguishes a traced build from a normal one.
         * Without it `ae build --trace` after a plain build is served the
         * cached untraced binary, which runs fine and produces no trace at
         * all: the same silent-staleness shape as the imported-module miss
         * (#1421). Any flag that changes the emitted code has to reach the
         * key. */
        /* Every flag that changes the emitted code, not just --trace. A
         * --coverage build after a plain build of the same source was served
         * the cached uninstrumented binary: it ran, produced no .gcno and no
         * .gcda, and reported zero coverage for code that was in fact tested.
         * --profile and --size had the same silent hole. */
        char build_mode[96] = "build";
        if (g_units > 1) snprintf(build_mode, sizeof(build_mode), "build+units%d", g_units);
        if (g_trace)    strncat(build_mode, "+trace",    sizeof(build_mode) - strlen(build_mode) - 1);
        if (g_coverage) strncat(build_mode, "+coverage", sizeof(build_mode) - strlen(build_mode) - 1);
        if (g_profile)  strncat(build_mode, "+profile",  sizeof(build_mode) - strlen(build_mode) - 1);
        if (g_size)     strncat(build_mode, "+size",     sizeof(build_mode) - strlen(build_mode) - 1);
        if (g_stack_check) strncat(build_mode, "+stack", sizeof(build_mode) - strlen(build_mode) - 1);
        if (g_null_check) strncat(build_mode, "+null", sizeof(build_mode) - strlen(build_mode) - 1);
        char* libs_salt = ae_binimport_salt();
        char* build_mode_full = libs_salt ? ae_strdup_printf("%s%s", build_mode, libs_salt) : NULL;
        free(libs_salt);
        build_key_salt = ae_define_salt(build_mode_full);
        /* #3599: a source with no depfile yet has no entry to find (its key
         * would come from walking two directory trees, and builds publish
         * under the depfile's), so the lookup and its walk are skipped; the
         * build asks aetherc for the depfile and publishes under its key. */
        if (!cache_lookup_can_hit(file)) {
            cache_key = 0;
            if (tc.verbose) fprintf(stderr, "[cache] miss: no depfile yet, nothing to look up\n");
        } else {
            cache_key = compute_cache_key(file, extra_files, quick ? "O0" : "O2",
                                          build_key_salt);
        }
        if (cache_key != 0) {
            init_cache_dir();
            snprintf(cached_exe, sizeof(cached_exe), "%s/%016llx" EXE_EXT,
                     s_cache_dir, cache_key);
            if (path_exists(cached_exe)) {
                if (tc.verbose) fprintf(stderr, "[cache] hit: %016llx\n", cache_key);
                cache_touch(cached_exe);   /* least-recently-USED, for the cap */
                cache_touch_depfile(file); /* and its depfile, for the 30-day sweep */
                if (copy_file(cached_exe, exe_file)) {
                    printf("Built (cache hit): %s\n", exe_file);
                    return 0;
                }
                if (tc.verbose) fprintf(stderr, "[cache] copy failed; falling through to rebuild\n");
            } else if (tc.verbose) {
                fprintf(stderr, "[cache] miss: %016llx\n", cache_key);
            }
            /* #1882: cold build — aetherc writes the dep manifest,
             * which goes to the source's stable slot for the next run's exact
             * key. Set whether
             * or not the copy above failed; a rebuild still wants the deps. */
            cache_manifest_begin(file, g_emit_deps_path, sizeof(g_emit_deps_path));
        } else {
            /* #2538: no key, because a tree walk could not see every file, or
             * because the last build's module flags no longer resolve (a
             * package removed since, with the module that asked for it). The
             * manifest needs neither, so ask for it anyway; the key recomputed
             * from it below is one this build can publish under. */
            cache_manifest_begin(file, g_emit_deps_path, sizeof(g_emit_deps_path));
        }
    }

    if (is_cross)      printf("Building %s (cross: %s)...\n", file, target);
    else               printf("Building %s%s...\n", file, is_wasm ? " (wasm)" : "");
    /* stdout is block-buffered when piped, stderr is not, so without this a
     * failing build prints its diagnostics before the line saying what was
     * being built. */
    fflush(stdout);

    // (The binary-import prepass ran before the cache check: see there.)

    // Host-bridge prepass: queue libaether_host_<lang>.a for any
    // `import contrib.host.<lang>` in the entry file. See cmd_run.
    if (!prepare_host_bridge_imports(file)) return 1;

    // Step 1: .ae to .c
    build_aetherc_cmd(cmd, sizeof(cmd), file, c_file);

    // Always run visible on failure; print diagnostic on Windows. Keep stderr
    // so compiler warnings (e.g. #1780 self-shadowing import) survive a plain
    // `ae build`; run_cmd_quiet had dropped them.
    char clog[1024];
    compile_log_path(clog, sizeof(clog));
    int aetherc_ret = tc.verbose ? run_cmd(cmd) : run_cmd_capture_stdout(cmd, clog);
    if (aetherc_ret != 0) {
        char note[AE_EXIT_NOTE_MAX];
        exit_status_note(note, sizeof(note), aetherc_ret);
        if (!tc.verbose) dump_captured_stdout(clog);
        remove(clog);
        fprintf(stderr, "Compilation failed.%s\n", note);
        ae_report_newer_release(stderr);
        return 1;
    }
    remove(clog);

    /* #2500: aetherc has now written the depfile, so the key every later
     * build of this source computes folds in its exact dependencies, not
     * the tree walk the key above fell back to. Publishing under the cold
     * key left the entry where no build looks it up: the second identical
     * build missed, compiled again and published a second copy, and only
     * the third hit. `ae run` recomputes here too (#1882). */
    cache_note_module_flags(c_file);
    if (cache_eligible && g_emit_deps_path[0]) {
        /* A build that had no key (an incomplete walk, #2538) starts caching
         * here when the depfile gives it one. */
        unsigned long long dk = cache_store_key(file, extra_files, quick ? "O0" : "O2",
                                                build_key_salt);
        if (dk != 0 && dk != cache_key && tc.verbose)
            fprintf(stderr, "[cache] publish key: %016llx\n", dk);
        /* None: nothing is stored, as in `ae run` (#4269). */
        cache_key = dk;
        if (cache_key != 0) {
            init_cache_dir();
            snprintf(cached_exe, sizeof(cached_exe), "%s/%016llx" EXE_EXT,
                     s_cache_dir, cache_key);
        }
    }

    /* #1243 --emit=obj: aetherc has written the generated C; compile it to a
     * single object and stop. No link, no `main`, so the caller drops the .o
     * into their own build. The generated C stays in the temp dir it was
     * written to, which is the point: nothing to check in, nothing to go
     * stale. */
    if (g_emit_obj) {
        char obj_file[2048];
        if (output_name) {
            /* Honour -o exactly, the way `cc -c` does: a `%.o: %.ae` rule
               passes `-o $@` and must get that path, not a decorated one. */
            snprintf(obj_file, sizeof(obj_file), "%s", output_name);
        } else {
            /* Derive from the generated C rather than from exe_file: c_file
               already encodes the same project / dev / plain-source layout
               choice, and carries no EXE_EXT to strip. */
            snprintf(obj_file, sizeof(obj_file), "%s", nominal_c);
            size_t ol = strlen(obj_file);
            if (ol > 2 && strcmp(obj_file + ol - 2, ".c") == 0) {
                obj_file[ol - 1] = 'o';
            } else {
                snprintf(obj_file + ol, sizeof(obj_file) - ol, ".o");
            }
        }
        /* #1648: under --target the object must be in the TARGET's format,
         * so it goes through `zig cc -target <t> -c` rather than the host CC.
         * AE_CC/CC are deliberately not consulted on this path — they name a
         * host compiler, and honouring them would silently produce a host
         * object for a command that asked for a cross one. */
        if (is_cross) {
            if (run_cross_compile_obj(c_file, obj_file, !quick, ztriple) != 0) {
                fprintf(stderr, "Failed to compile the generated C to an object.\n");
                return 1;
            }
            if (!keep_generated_c()) remove(c_file);
            printf("Built object: %s\n", obj_file);
            printf("       target %s: link it on a matching host, or with the same "
                   "cross target.\n", target);
            return 0;
        }
        /* The compiler a native build drives, with the compile flags the
         * executable's compile step uses (#3812). On Windows that is the
         * compiler every other native build uses: `command -v` is a POSIX
         * shell builtin, and through cmd.exe it printed "El sistema no puede
         * encontrar la ruta especificada" and failed, so this path once fell
         * back to a bare `cc` that only an MSYS2 shell has. */
        if (!build_obj_compile_cmd(cmd, sizeof(cmd), c_file, obj_file, !quick)) return 1;
        if (tc.verbose) fprintf(stderr, "ae: %s\n", cmd);
        int orc = run_cmd(cmd);
        if (orc != 0) {
            fprintf(stderr, "Failed to compile the generated C to an object.\n");
            return 1;
        }
        /* The object is the artifact; the C it came from is an intermediate,
         * removed as the executable build removes it (it used to be left
         * beside the source as <base>.c). */
        if (!keep_generated_c()) remove(c_file);
        printf("Built object: %s\n", obj_file);
        printf("Link it with `ae cflags --libs` (or -laether) from your own build.\n");
        return 0;
    }

    /* #996 --emit=csrc: aetherc has written the portable `.c`, the catalog `.h`
     * and the machine-readable `.catalog.json` (via --emit-catalog-header /
     * --emit-catalog-json, appended by build_aetherc_cmd). No gcc: the artifact
     * IS the source. Keep the .c (don't remove it), report the paths, and stop. */
    if (g_emit_csrc) {
        char h_file[2048], j_file[2048];
        snprintf(h_file, sizeof(h_file), "%s", c_file);
        size_t hl = strlen(h_file);
        if (hl > 2 && h_file[hl-2] == '.' && h_file[hl-1] == 'c') h_file[hl-1] = 'h';
        snprintf(j_file, sizeof(j_file), "%s", c_file);
        size_t jl = strlen(j_file);
        if (jl > 2 && j_file[jl-2] == '.' && j_file[jl-1] == 'c') j_file[jl-2] = '\0';
        size_t jb = strlen(j_file);
        snprintf(j_file + jb, sizeof(j_file) - jb, ".catalog.json");
        printf("Emitted C source: %s\n", c_file);
        printf("Emitted header:   %s\n", h_file);
        printf("Emitted catalog:  %s\n", j_file);
        printf("Compile it against the runtime with `ae cflags` (or feed to WASM / static-link).\n");
        return 0;
    }

    // Step 2: .c to executable (or wasm) with runtime.
    // toml [[bin]] extra_sources were already merged into extra_files
    // above (before the cache check), so no further reading is needed.
    //
    // An executable needs an entry point, and saying so here beats the
    // linker's `undefined reference to WinMain`. Library modes never get
    // here with g_emit_exe set; --emit=both reaches it on its exe pass.
    if (g_emit_exe && !g_emit_lib && !require_entry_point(c_file, file)) {
        return 1;
    }
    // Cross builds run a multi-step compile/archive/link sequence that
    // surfaces its own errors, so they bypass the shared command run.
    int build_ret;
    if (is_cross) {
        const char* extra = extra_files[0] ? extra_files : NULL;
        build_ret = run_cross_build(c_file, exe_file, !quick, extra, ztriple,
                                    g_emit_lib != 0, g_emit_staticlib != 0);
        if (build_ret != 0) {
            fprintf(stderr, "Build failed.\n");
            return 1;
        }
    } else {
        if (is_wasm) {
            if (!build_wasm_cmd(cmd, sizeof(cmd), c_file, exe_file)) {
                return 1;
            }
        } else {
            const char* extra = extra_files[0] ? extra_files : NULL;
            build_gcc_cmd(cmd, sizeof(cmd), c_file, exe_file, !quick, extra);
        }
        /* Warnings-visible like the `ae run` path: with #1252 fixed the C
         * compiler's -Wformat findings map to the user's .ae lines, and a
         * fully quiet compile would hide them. Errors still re-run loud. */
        char blog[1024];
        compile_log_path(blog, sizeof(blog));
        build_ret = tc.verbose ? run_cmd(cmd) : run_cmd_capture_stdout(cmd, blog);
        if (build_ret != 0) {
            if (!tc.verbose) dump_captured_stdout(blog);
            remove(blog);
            fprintf(stderr, "Build failed.\n");
            if (!is_wasm) hint_extra_beside_module_sources(c_file, extra_files[0] ? extra_files : NULL);
            return 1;
        }
        remove(blog);
    }

    if (cache_eligible &&
        !cache_store_key_holds(cache_key, file, extra_files, quick ? "O0" : "O2", build_key_salt))
        cache_key = 0;

    // Clean up intermediate C file — ae build produces a binary, not C source
    /* AE_KEEP_C=1 keeps it, beside the output as <output>.c, for a look at
     * the C a build compiled: CI's strict C11 check of the whole sweep
     * reads the C the sweep kept, rather than generating it again
     * (tests/compiler/test_msvc_compat.sh, #2885). */
    if (!keep_generated_c()) remove(c_file);

    /* #2297: Windows has no rpath: the DLLs this output loads (binary
     * imports, the shared runtime) go next to it. */
    if (!is_cross) ae_stage_windows_dlls(exe_file);

#ifdef __APPLE__
    /* macOS clang bakes the `-o` value into the dylib's install_name at
     * link time. A dylib built via `--emit=lib -o libfoo` ends up with
     * install_name `libfoo` (no extension, no directory), which dyld
     * cannot resolve when a statically-linked consumer tries to load it.
     * Rewrite the id to @rpath/<basename> so consumers that pass
     * -Wl,-rpath,<dir> at link time can find the lib.
     *
     * cmd_build_namespace does its own install_name fixup after its
     * post-rename step — this block is for direct `ae build --emit=lib`. */
    /* Only a Mach-O dylib has an install_name. A static archive has none, and
     * neither does a dylib for a non-Darwin target, so running the tool on
     * either fails and prints a warning about dlopen for output nothing will
     * ever dlopen. A cross Darwin target still needs the fixup, since the
     * install_name is baked by the linker regardless of which host ran it. */
    int target_is_darwin = !is_cross ||
                           (target && (strstr(target, "macos") ||
                                       strstr(target, "darwin") ||
                                       strstr(target, "ios")));
    if (g_emit_lib && !g_emit_exe && !g_emit_staticlib && target_is_darwin) {
        const char* base = strrchr(exe_file, '/');
        base = base ? base + 1 : exe_file;
        char id_cmd[4096];
        snprintf(id_cmd, sizeof(id_cmd),
                 "install_name_tool -id '@rpath/%s' '%s' 2>/dev/null",
                 base, exe_file);
        if (system(id_cmd) != 0) {
            fprintf(stderr, "Warning: install_name_tool failed on %s; "
                            "consumers may fail to dlopen.\n", exe_file);
        }
        /* See cmd_build_namespace: the id rewrite invalidates ld64's ad-hoc
         * signature, and the loader's answer to that is SIGKILL, not an
         * error. */
        macos_prepare_binary(exe_file);
    }
#endif

    // Populate the build cache so the next identical-input build is a
    // copy-from-cache instead of an aetherc + gcc round-trip. Copy to a
    // private temp beside the slot, publish by atomic rename (#1032) —
    /* Ad-hoc re-sign + quarantine-clear BEFORE the cache copy, so both
     * the fresh exe and its cached clone skip the one-time syspolicyd
     * evaluation stall on first run. */
    macos_prepare_binary(exe_file);

    // a concurrent `ae run` cache hit must never exec a half-copied exe.
    if (cache_eligible && cache_key != 0 && cached_exe[0]) {
        char cache_tmp[1100];
        snprintf(cache_tmp, sizeof(cache_tmp), "%s.tmp.%d", cached_exe, (int)getpid());
        if (!copy_file(exe_file, cache_tmp)) {
            if (tc.verbose) fprintf(stderr, "[cache] write failed for %016llx\n", cache_key);
        } else if (cache_publish(cache_tmp, cached_exe) != 0) {
            remove(cache_tmp);
            if (tc.verbose) fprintf(stderr, "[cache] publish failed for %016llx\n", cache_key);
        } else {
            if (tc.verbose) fprintf(stderr, "[cache] wrote: %016llx\n", cache_key);
            cache_note_published();
            cache_enforce_limit(cached_exe, 0);
        }
    }

    printf("Built: %s\n", exe_file);
    if (is_cross) {
        printf("       target %s: copy to a matching host to run.\n", target);
    }
    if (is_wasm) {
        // .wasm file is co-located with .js
        /* The .js path with its extension swapped, whole (#2862): copied
         * into a buffer the size of the .js path's, `.wasm` (two bytes
         * longer) ran past its end. */
        const char* js_ext = strrchr(exe_file, '.');
        int stem_len = js_ext ? (int)(js_ext - exe_file) : (int)strlen(exe_file);
        char* wasm_file = ae_path_printf("%.*s%s", stem_len, exe_file, js_ext ? ".wasm" : "");
        printf("       %s\n", wasm_file);
        free(wasm_file);
        printf("Run with: node %s\n", exe_file);
    }
    return 0;
}

/* A project name becomes a directory and is written into aether.toml's
 * strings and into the string the starter program prints, so it is held to
 * what is safe in all three: ASCII letters, digits, '-' and '_', starting
 * with a letter, one path component long (255 bytes at most, NAME_MAX on
 * the file systems Aether runs on). A `"` broke both files, a `${...}` put
 * an interpolation into the starter program, a '/' made nested directories,
 * and an empty name wrote aether.toml at the file system root. The device
 * names Windows reserves (con, nul, com1, ...) are refused everywhere, so a
 * project made on one system opens on the others. */
static bool init_name_ok(const char* name) {
    size_t n = strlen(name);
    if (n == 0 || n > 255) return false;
    char c0 = name[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    char low[5] = {0};
    if (n <= 4) {
        for (size_t i = 0; i < n; i++)
            low[i] = (char)((name[i] >= 'A' && name[i] <= 'Z') ? name[i] - 'A' + 'a' : name[i]);
        if (strcmp(low, "con") == 0 || strcmp(low, "prn") == 0 ||
            strcmp(low, "aux") == 0 || strcmp(low, "nul") == 0) return false;
        if (n == 4 && (strncmp(low, "com", 3) == 0 || strncmp(low, "lpt", 3) == 0) &&
            low[3] >= '0' && low[3] <= '9') return false;
    }
    return true;
}

static int cmd_init(int argc, char** argv) {
    if (argc < 1 || argv[0][0] == '-') {
        fprintf(stderr, "Usage: ae init <name>\n");
        return 1;
    }

    const char* name = argv[0];
    if (!init_name_ok(name)) {
        fprintf(stderr,
                "Error: '%s' is not a project name. Use letters, digits, '-' and '_',\n"
                "starting with a letter (and not a device name Windows reserves, such as\n"
                "con or nul).\n", name);
        return 1;
    }

    if (dir_exists(name)) {
        fprintf(stderr, "Error: Directory '%s' already exists.\n", name);
        return 1;
    }

    printf("Creating new Aether project '%s'...\n\n", name);
    mkdirs(name);

    /* Each file opened "wb": its lines end in LF on every platform, as
     * the formatter writes them. In text mode Windows wrote CRLF, and `ae
     * fmt --check` refused the starter src/main.ae ae init had just made
     * (tests/integration/ae_init_starter). */
    char path[1024];
    FILE* f;

    // aether.toml
    snprintf(path, sizeof(path), "%s/aether.toml", name);
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "Error: Could not create %s\n", path); return 1; }
    fprintf(f, "[package]\n");
    fprintf(f, "name = \"%s\"\n", name);
    fprintf(f, "version = \"0.1.0\"\n");
    fprintf(f, "description = \"A new Aether project\"\n");
    /* A comment, not a value: the license is the author's to choose, and
     * a scaffold that wrote one claimed it for every project made. */
    fprintf(f, "# license = \"MIT\"  # The license you publish under, as an SPDX identifier\n");
    /* #1901: a scaffolded project is an application, so it exports nothing by
     * default. The commented key is the only place a would-be PUBLISHER finds
     * out the declaration exists -- without it, a package installs fine and
     * then exports nothing, which reads as a resolver bug rather than a
     * missing line in the publisher's own manifest. */
    fprintf(f, "# modules = \"mylib, mylib/internal\"  "
               "# Importable modules, if this is a library\n");
    fprintf(f, "# modules = \".\"  "
               "# Export the package ROOT (for a core/*.ae package whose "
               "modules import each other as import core.*)\n\n");
    fprintf(f, "[[bin]]\n");
    fprintf(f, "name = \"%s\"\n", name);
    fprintf(f, "path = \"src/main.ae\"\n\n");
    fprintf(f, "[dependencies]\n\n");
    fprintf(f, "[build]\n");
    fprintf(f, "target = \"native\"\n");
    fprintf(f, "# link_flags = \"-lsqlite3 -lcurl\"  # Add extra linker flags\n");
    fclose(f);

    // src/main.ae
    snprintf(path, sizeof(path), "%s/src", name);
    mkdirs(path);
    snprintf(path, sizeof(path), "%s/src/main.ae", name);
    f = fopen(path, "wb");
    if (f) {
        fprintf(f, "main() {\n");
        fprintf(f, "    println(\"Hello from %s!\")\n", name);
        fprintf(f, "}\n");
        fclose(f);
    }

    // tests/main_test.ae
    snprintf(path, sizeof(path), "%s/tests", name);
    mkdirs(path);
    snprintf(path, sizeof(path), "%s/tests/main_test.ae", name);
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "Error: Could not create %s\n", path); return 1; }
    fputs("import std.spec\n\n"
          "main() {\n"
          "    fw = spec.init()\n\n"
          "    spec.describe(fw, \"addition\") {\n"
          "        spec.it(\"adds two numbers\") callback {\n"
          "            spec.assert_eq(2 + 3, 5, \"2 + 3\")\n"
          "        }\n"
          "    }\n\n"
          "    return spec.run_summary(fw)\n"
          "}\n", f);
    fclose(f);

    // README.md
    snprintf(path, sizeof(path), "%s/README.md", name);
    f = fopen(path, "wb");
    if (f) {
        fprintf(f, "# %s\n\nAn Aether project.\n\n", name);
        fprintf(f, "## Quick Start\n\n```bash\nae run\n```\n\n");
        fprintf(f, "## Build\n\n```bash\nae build\n```\n\n");
        fprintf(f, "## Test\n\n```bash\nae test\n```\n");
        fclose(f);
    }

    // .gitignore
    snprintf(path, sizeof(path), "%s/.gitignore", name);
    f = fopen(path, "wb");
    if (f) {
        fprintf(f, "target/\nbuild/\n*.o\n");
        fclose(f);
    }

    printf("  Created %s/aether.toml\n", name);
    printf("  Created %s/src/main.ae\n", name);
    printf("  Created %s/tests/main_test.ae\n", name);
    printf("  Created %s/README.md\n", name);
    printf("  Created %s/.gitignore\n\n", name);
    printf("Get started:\n");
    printf("  cd %s\n", name);
    printf("  ae run\n");

    return 0;
}

// Set an environment variable for child processes (cross-platform).
// Mirrors the AETHER_HOME pattern above; overrides any existing value.
static void ae_set_env(const char* name, const char* value) {
#ifdef _WIN32
    /* Whole, however long: PATH goes through here (#4261). */
    char* set = ae_path_printf("%s=%s", name, value);
    _putenv(set);   /* the CRT copies it */
    free(set);
#else
    setenv(name, value, 1);
#endif
}

// Clear an environment variable for child processes (cross-platform).
static void ae_unset_env(const char* name) {
#ifdef _WIN32
    char buf[2200];
    snprintf(buf, sizeof(buf), "%s=", name);
    _putenv(buf);
#else
    unsetenv(name);
#endif
}

// Read an entire file into a malloc'd NUL-terminated buffer. Returns NULL
// on failure (missing file, read error). Caller frees. *out_len (optional)
// receives the byte length actually read.
static char* ae_read_file(const char* path, long* out_len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char* buf = (char*)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    if (out_len) *out_len = (long)got;
    return buf;
}

// Emit one file's TAP report into the aggregate stream, renumbering its
// test points to continue from *point. The child wrote a full standalone
// TAP document (its own `TAP version 13` header and `1..n` plan); we strip
// those two lines and renumber every `ok N`/`not ok N` point, passing the
// indented YAML diagnostic blocks through unchanged so they stay attached
// to their point.
static void tap_emit_child(const char* report, int* point) {
    const char* p = report;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        // Classify the line by its prefix.
        if (strncmp(p, "TAP version", 11) == 0) {
            // child header — drop (the aggregate emits its own)
        } else if (strncmp(p, "1..", 3) == 0) {
            // child plan line — drop (the aggregate emits its own at end)
        } else if (strncmp(p, "ok ", 3) == 0 || strncmp(p, "not ok ", 7) == 0) {
            const char* rest = (p[0] == 'o') ? p + 3 : p + 7;
            const char* verb = (p[0] == 'o') ? "ok" : "not ok";
            // Skip the child's point number.
            while (rest < p + len && *rest >= '0' && *rest <= '9') rest++;
            (*point)++;
            printf("%s %d%.*s\n", verb, *point, (int)((p + len) - rest), rest);
        } else {
            // Diagnostic / blank / other line — pass through verbatim.
            printf("%.*s\n", (int)len, p);
        }
        if (!eol) break;
        p = eol + 1;
    }
}

/* Test-file collection for `ae test` (#1682).
 *
 * The list grows with what is found. It used to be a fixed 256 entries with
 * the read loop stopping there, which in a repository with 593 test files ran
 * 256 of them and printed "256 total": a suite reporting a full pass over
 * fewer than half its tests. */
static int test_files_push(char*** list, int* count, int* cap, const char* path) {
    if (*count == *cap) {
        int next = *cap ? *cap * 2 : 64;
        char** grown = (char**)realloc(*list, (size_t)next * sizeof(char*));
        if (!grown) return 0;
        *list = grown;
        *cap = next;
    }
    char* copy = strdup(path);
    if (!copy) return 0;
    (*list)[(*count)++] = copy;
    return 1;
}

static void test_files_free(char** list, int count) {
    for (int i = 0; i < count; i++) free(list[i]);
    free(list);
}

/* Path spellings that mean the same directory, made comparable.
 *
 * Separators are normalised because Windows lists what `dir /b /s` prints,
 * which is backslashed and absolute, while the target arrives however the
 * caller wrote it (MSYS2 hands a native binary forward slashes). Case is
 * folded there too, where two spellings that differ only in case are the same
 * directory. */
static void path_normalize(const char* in, char* out, size_t cap) {
    size_t i = 0;
    for (; in[i] && i + 1 < cap; i++) {
        char c = in[i] == '\\' ? '/' : in[i];
#ifdef _WIN32
        c = (char)tolower((unsigned char)c);
#endif
        out[i] = c;
    }
    out[i] = '\0';
}

/* A `fixtures/` directory holds input to a test rather than tests.
 *
 * The spec reporter's fixtures are suites that fail on purpose, so that its
 * own shell test can assert on the failure rows. They match the *_test.ae
 * naming convention, and sweeping them up reported a failure for a component
 * that was working exactly as intended.
 *
 * The path checked here is relative to the directory being searched, so a
 * fixtures directory is never walked into but can still be named as the
 * target: `ae test path/to/fixtures` runs what is in it, which is exactly what
 * the reporter's own test does. */
static int path_has_fixtures_dir(const char* path) {
    for (const char* p = path; (p = strstr(p, "fixtures")) != NULL; p += 8) {
        int at_start = (p == path) || p[-1] == '/' || p[-1] == '\\';
        char after = p[8];
        if (at_start && (after == '/' || after == '\\')) return 1;
    }
    return 0;
}

/* Appends the tests under `test_dir` to the list: files named test_*.ae or
 * *_test.ae (like pytest's test_*.py or Go's *_test.go), with any fixtures/
 * directory below `test_dir` left out. Returns 0 when out of memory, else 1,
 * also when the directory holds no test at all. */
static int test_collect_dir(const char* test_dir, char*** files, int* count, int* cap) {
    char find_cmd[4096 + 128];
#ifdef _WIN32
    snprintf(find_cmd, sizeof(find_cmd),
        "dir /b /s \"%s\\*.ae\" 2>nul", test_dir);
#else
    snprintf(find_cmd, sizeof(find_cmd),
        "find \"%s\" \\( -name 'test_*.ae' -o -name '*_test.ae' \\) -type f 2>/dev/null | sort",
        test_dir);
#endif
    FILE* pipe = popen(find_cmd, "r");
    if (!pipe) return 1;
    char line[4096];
    int oom = 0;
    while (fgets(line, sizeof(line), pipe)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strlen(line) == 0) continue;
        const char* base = strrchr(line, '/');
        if (!base) base = strrchr(line, '\\');
        base = base ? base + 1 : line;
        if (strncmp(base, "test_", 5) != 0) {
            // Check *_test.ae pattern
            const char* ext = strstr(base, "_test.ae");
            if (!ext || strcmp(ext, "_test.ae") != 0) continue;
        }
        /* The rule applies below the directory being searched, so the path
         * is taken relative to it. When the two spellings do not line up
         * the rule is not applied at all: running a fixture is a visible,
         * fixable annoyance, and silently skipping a real test is the
         * failure this whole change is about. */
        char line_norm[4096], root_norm[4096];
        path_normalize(line, line_norm, sizeof(line_norm));
        path_normalize(test_dir, root_norm, sizeof(root_norm));
        size_t root_len = strlen(root_norm);
        while (root_len > 0 && root_norm[root_len - 1] == '/') root_len--;
        if (strncmp(line_norm, root_norm, root_len) == 0) {
            const char* rel = line_norm + root_len;
            while (*rel == '/') rel++;
            if (path_has_fixtures_dir(rel)) continue;
        }
        if (!test_files_push(files, count, cap, line)) {
            oom = 1;
            break;
        }
    }
    pclose(pipe);
    return !oom;
}

static int cmd_test(int argc, char** argv) {
    // Structured-report format (opt-in via --format=<fmt>). NULL = default
    // human output. "tap" = one aggregated TAP v13 stream; "aeocha" = one
    // aeocha-v1 block per test file. In a report mode the per-file progress
    // lines and the human summary are suppressed so stdout carries only the
    // machine-readable stream; the process exit code still reflects pass/fail.
    const char* report_format = NULL;   // value passed to children via AE_SPEC_FORMAT
    const char* format_label = NULL;    // as the user typed it (for diagnostics)
    int list_only = 0;                  // --list: print what would run, run nothing
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--list") == 0) {
            list_only = 1;
        } else if (strncmp(argv[i], "-D", 2) == 0) {
            /* Build symbols for the tests, as for `ae build`; the project's
             * `[build] defines` join them below. */
            if (ae_define_arg(argc, argv, &i) < 0) return 1;
        } else if (strncmp(argv[i], "--format=", 9) == 0) {
            format_label = argv[i] + 9;
            if (strcmp(format_label, "tap") == 0) {
                report_format = "tap";
            } else if (strcmp(format_label, "aeocha") == 0 ||
                       strcmp(format_label, "aeocha-v1") == 0) {
                report_format = "aeocha";
            } else {
                fprintf(stderr,
                    "Error: unknown --format '%s' (want 'tap' or 'aeocha-v1')\n",
                    format_label);
                return 1;
            }
        }
    }
    /* Every argument that is not a flag names a test file or a directory to
     * search, and every one of them runs, in the order given (#2752). The
     * loop used to keep only one, so `ae test a.ae b.ae` dropped b.ae
     * without a word and a failing test in it passed the run. */
    const char** targets = (const char**)malloc(sizeof(char*) * (size_t)(argc > 0 ? argc : 1));
    if (!targets) {
        fprintf(stderr, "Error: out of memory collecting test targets\n");
        return 1;
    }
    int ntargets = 0;
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "-D", 2) == 0) {
            if (argv[i][2] == '\0') i++;   /* `-D NAME`: the name is not a target */
            continue;
        }
        if (argv[i][0] != '-') {
            if (!is_safe_path(argv[i])) {
                fprintf(stderr, "Error: Invalid characters in path\n");
                free(targets);
                return 1;
            }
            targets[ntargets++] = argv[i];
        }
    }
    /* The tests compile against the project's [dependencies] and [patch], as
     * `ae build` and `ae run` do. They used to be skipped here, so a project
     * whose program built and ran against a dependency had every test that
     * imported it fail to compile, the import unresolved. The manifest is
     * found by walking up from the cwd and a [patch] path is taken relative
     * to it, so this holds from any directory of the project. */
    if (ae_resolve_dependencies() < 0) { free(targets); return 1; }
    load_defines_from_toml();

    // Collect test files. Grown as they are found rather than capped: a fixed
    // ceiling here read the first N files and reported N as the suite total,
    // so a repository with more tests than that saw a green summary for a run
    // that never opened the rest (#1682).
    char** test_files = NULL;
    int test_count = 0;
    int test_cap = 0;
    int collected = 1;

    if (ntargets == 0) {
        if (!dir_exists("tests")) {
            printf("No tests/ directory found.\n");
            printf("Create tests in tests/ or run: ae test <file.ae>\n");
            free(targets);
            return 0;
        }
        collected = test_collect_dir("tests", &test_files, &test_count, &test_cap);
    }
    for (int t = 0; t < ntargets && collected; t++) {
        const char* target = targets[t];
        if (dir_exists(target)) {
            /* A directory runs its tests/ subdirectory when it has one (a
             * project root), else what is directly in it and below. */
            char resolved[4096];
            snprintf(resolved, sizeof(resolved), "%s/tests", target);
            collected = test_collect_dir(dir_exists(resolved) ? resolved : target,
                                         &test_files, &test_count, &test_cap);
        } else if (path_exists(target)) {
            collected = test_files_push(&test_files, &test_count, &test_cap, target);
        } else {
            /* A target that does not exist is an error. It used to fall
             * back to ./tests, so a mistyped name ran something else and
             * could pass. */
            fprintf(stderr, "Error: no such test file or directory: %s\n", target);
            test_files_free(test_files, test_count);
            free(targets);
            return 1;
        }
    }
    free(targets);
    if (!collected) {
        fprintf(stderr, "Error: out of memory collecting test files\n");
        test_files_free(test_files, test_count);
        return 1;
    }

    if (list_only) {
        for (int i = 0; i < test_count; i++) printf("%s\n", test_files[i]);
        test_files_free(test_files, test_count);
        return 0;
    }

    if (test_count == 0) {
        if (report_format) {
            // Keep stdout valid machine output even with no tests.
            if (strcmp(report_format, "tap") == 0) {
                printf("TAP version 13\n1..0\n");
            }
        } else {
            printf("No test files found. A test is a file named test_*.ae or *_test.ae\n"
                   "(see docs/testing.md).\n");
        }
        return 0;
    }

    if (!report_format) {
        printf("Running %d test(s)...\n\n", test_count);
    }

    // In a report mode, children emit a structured report to a per-file
    // path we hand them via AE_SPEC_REPORT; AE_SPEC_FORMAT selects the
    // shape. A std.spec-based test writes it in run_summary(); a
    // hand-rolled test ignores the env entirely (its exit code still
    // counts). We collect each report and aggregate after the loop.
    if (report_format) {
        ae_set_env("AE_SPEC_FORMAT", report_format);
    }
    char** reports = (char**)calloc((size_t)test_count, sizeof(char*));
    int* child_rc = (int*)calloc((size_t)test_count, sizeof(int));   // <0 => compile/build error (no run); else exit code
    /* Outside the tree the tests are built in the private temp directory
     * (#3745); one that cannot be made has said why. */
    if (!reports || !child_rc || (!tc.dev_mode && !ae_private_temp_dir())) {
        if (!reports || !child_rc)
            fprintf(stderr, "Error: out of memory preparing %d test(s)\n", test_count);
        free(reports);
        free(child_rc);
        test_files_free(test_files, test_count);
        return 1;
    }

    int passed = 0, failed = 0;

    for (int i = 0; i < test_count; i++) {
        const char* test = test_files[i];
        /* What the test imports in compiled form is linked into it alone, as
         * `ae run` links it (#4261). A library refused fails this test and
         * says why above its line; a host bridge that is not there is left
         * to the link, which the project's own link flags may satisfy. */
        fflush(stdout);
        bool imports_ok = prepare_binary_imports(test);
        (void)prepare_host_bridge_imports(test);
        if (!report_format) {
            printf("  %-45s ", test);
            fflush(stdout);
        }

        char c_file[2048], exe_file[2048], cmd[AE_CMD_BUF];
        char report_file[2048];

        /* The build products carry this process's pid as well as the test
         * index: two `ae test` runs of the same toolchain at once (a test
         * suite's shell drivers on parallel workers, two terminals) used to
         * share `build/_test_0.c` and `_ae_spec_0.txt`, so one run's
         * `remove` or rewrite landed on the other's — "FAIL (build)" for a
         * test that builds clean alone. `ae run` has keyed its temp files on
         * the pid for the same reason (#1032). Outside the tree each process
         * has a private temp directory of its own, which keeps two runs
         * apart as well. */
        int pid = (int)getpid();
        if (tc.dev_mode) {
            snprintf(c_file, sizeof(c_file), "%s/build/_test_%d_%d.c", tc.root, pid, i);
            snprintf(exe_file, sizeof(exe_file), "%s/build/_test_%d_%d" EXE_EXT, tc.root, pid, i);
            snprintf(report_file, sizeof(report_file), "%s/build/_ae_spec_%d_%d.txt", tc.root, pid, i);
        } else {
            /* In the private temp directory (#3745): written, compiled and
             * run, so no one else may be able to make or change them. The
             * directory was made above, and these short names fit. */
            char nc[64], ne[64], nr[64];
            snprintf(nc, sizeof(nc), "test_%d.c", i);
            snprintf(ne, sizeof(ne), "test_%d" EXE_EXT, i);
            snprintf(nr, sizeof(nr), "spec_%d.txt", i);
            ae_private_temp_path(c_file, sizeof(c_file), nc);
            ae_private_temp_path(exe_file, sizeof(exe_file), ne);
            ae_private_temp_path(report_file, sizeof(report_file), nr);
        }

        // Compile .ae to .c
        // GCC conservatively assumes argv paths may be PATH_MAX-sized; cmd[8192]
        // is sufficient for real-world paths (compiler + test + c_file < 8KB).
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wformat-truncation"
#endif
        build_aetherc_cmd(cmd, sizeof(cmd), test, c_file);
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif
        if (!imports_ok || run_cmd_quiet(cmd) != 0) {
            if (!report_format) printf("FAIL (compile)\n");
            child_rc[i] = -1;
            failed++;
            continue;
        }

        // Compile .c to executable
        build_gcc_cmd(cmd, sizeof(cmd), c_file, exe_file, false, NULL);
        if (run_cmd_quiet(cmd) != 0) {
            if (!report_format) printf("FAIL (build)\n");
            child_rc[i] = -1;
            failed++;
            remove(c_file);
            continue;
        }

        // Run. In report mode, point the child at a fresh report path
        // (remove any stale file first so a child that doesn't write one
        // leaves no leftover to misread).
        if (report_format) {
            remove(report_file);
            ae_set_env("AE_SPEC_REPORT", report_file);
        }
        // AE_TEST_RUNNER, when set, wraps the test binary (wine, qemu-user,
        // ...) — see test_runner_prefix(). The AE_SPEC_* env pair above is
        // inherited straight through the wrapper, so structured reporting
        // works identically under a runner.
        {
            const char* runner = test_runner_prefix();
            snprintf(cmd, sizeof(cmd), "%s%s\"%s\"",
                     runner, *runner ? " " : "", exe_file);
        }
#ifdef _WIN32
        /* The libraries' directories, for this test's run alone. */
        const char* path_was = getenv("PATH");
        char* saved_path = path_was ? ae_path_printf("%s", path_was) : NULL;
        ae_windows_dll_path_for_run();
#endif
        int rc = run_cmd_quiet(cmd);
#ifdef _WIN32
        if (saved_path) ae_set_env("PATH", saved_path);
        free(saved_path);
#endif
        child_rc[i] = rc;
        if (rc == 0) {
            if (!report_format) printf("PASS\n");
            passed++;
        } else {
            if (!report_format) printf("FAIL (exit %d)\n", rc);
            failed++;
        }

        if (report_format) {
            reports[i] = ae_read_file(report_file, NULL);
            remove(report_file);
        }
        remove(c_file);
        remove(exe_file);
    }

    if (report_format) {
        ae_unset_env("AE_SPEC_FORMAT");
        ae_unset_env("AE_SPEC_REPORT");
    }

    if (report_format && strcmp(report_format, "tap") == 0) {
        // One aggregated TAP v13 stream: renumber every point across all
        // files into a single sequence, plan-at-end.
        printf("TAP version 13\n");
        int point = 0;
        for (int i = 0; i < test_count; i++) {
            if (reports[i]) {
                tap_emit_child(reports[i], &point);
            } else {
                // No structured report (hand-rolled test, or a
                // compile/build/crash before run_summary): one point from
                // the child's exit code.
                point++;
                const char* verb = (child_rc[i] == 0) ? "ok" : "not ok";
                printf("%s %d - %s # no structured report\n", verb, point, test_files[i]);
            }
        }
        printf("1..%d\n", point);
    } else if (report_format) {
        // aeocha-v1: one block per test file, each preceded by a `# <path>`
        // comment line so the blocks are separable (split on `version=1`).
        for (int i = 0; i < test_count; i++) {
            printf("# %s\n", test_files[i]);
            if (reports[i]) {
                fputs(reports[i], stdout);
                size_t l = strlen(reports[i]);
                if (l == 0 || reports[i][l - 1] != '\n') printf("\n");
            } else {
                // Synthesize a minimal v1 header for a file that emitted none.
                int ok = (child_rc[i] == 0);
                printf("version=1\ntotal=%d\npassed=%d\nfailed=%d\nerrored=0\n"
                       "duration_ms=0\nduration_ns=0\n---\n",
                       1, ok ? 1 : 0, ok ? 0 : 1);
            }
        }
    } else {
        printf("\n%d passed, %d failed, %d total\n", passed, failed, test_count);
    }

    for (int i = 0; i < test_count; i++) {
        free(reports[i]);
    }
    free(reports);
    free(child_rc);
    test_files_free(test_files, test_count);
    return (failed > 0) ? 1 : 0;
}

/* --- `ae add` release-artifact support (#1360) ------------------------
 *
 * `ae add` historically only ever git-cloned. The CONSUMING half of
 * binary packages was already built — prepare_binary_imports() reads a
 * `--emit=lib` artifact's aether_lib_meta() catalog and synthesizes an
 * Aether interface stub — so only the fetch was missing.
 *
 * Asset naming follows the convention Aether's own releases use:
 *   <repo>-<version>-<os>-<arch>.tar.gz
 * e.g. mylib-v1.2.0-linux-x86_64.tar.gz. We try the tarball, then the
 * zip, and fall back to the source archive when neither is present, so a
 * package that publishes no artifacts installs from its source (#1362).
 */

/* The host's shared-library file extension, for the bare-lib binary-package
 * path. Compile-time like ae_host_triple(): a Linux/FreeBSD host wants `.so`,
 * macOS `.dylib`, Windows `.dll`. */
static const char* ae_host_shlib_ext(void) {
#if defined(_WIN32)
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";   /* linux, freebsd, and other ELF hosts */
#endif
}

/* The shared-lib extension a release TRIPLE implies, by its OS prefix:
 * macos-* -> .dylib, windows-* -> .dll, everything else (linux-*, freebsd-*,
 * other ELF) -> .so. Used for `ae add --target <triple>`, where the artifact
 * to fetch is a FOREIGN platform's, so the host's own extension is wrong. */
static const char* ae_shlib_ext_for_triple(const char* triple) {
    if (!triple) return ae_host_shlib_ext();
    if (strncmp(triple, "macos-", 6) == 0)   return ".dylib";
    if (strncmp(triple, "windows-", 8) == 0) return ".dll";
    return ".so";
}

/* Last path component of "github.com/user/repo" -> "repo". */
static const char* ae_pkg_basename(const char* package) {
    const char* slash = strrchr(package, '/');
    return slash ? slash + 1 : package;
}

/* Verify a downloaded artifact against a `<asset>.sha256` sibling, when
 * the publisher provides one. A released binary deserves verification a
 * git tag does not need (#1360).
 *
 * Returns  1  verified,
 *          0  no checksum published (caller decides: the archive path
 *             warns and installs, as a first `ae add` of a source archive
 *             trusts what it fetched and pins it),
 *         -1  checksum published but MISMATCHED — always fatal.
 */
static int ae_verify_sha256(const char* archive, const char* url_base,
                            const char* asset, const char* tmp_dir) {
    char sum_url[2048], sum_path[1024];
    /* Refused rather than reported as unpublished: a caller told there is no
     * checksum carries on with an unverified artifact, and that is not what
     * happened here. */
    if (ae_sprintf(sum_url, sizeof(sum_url), "%s/%s.sha256", url_base, asset) != 0 ||
        ae_sprintf(sum_path, sizeof(sum_path), "%s/%s.sha256", tmp_dir, asset) != 0) {
        fprintf(stderr, "error: checksum location for %s does not fit\n", asset);
        return -1;
    }
    if (ae_download(sum_url, sum_path) != 0 || !path_exists(sum_path)) {
        return 0;   /* publisher shipped no checksum */
    }
    /* Read the published hex. Both sha256sum and shasum print
     * "<hex>  <name>", so take the first whitespace-delimited field and
     * ignore whatever path the publisher hashed. */
    char want_hex[128] = {0};
    FILE* sf = fopen(sum_path, "r");
    if (!sf) { remove(sum_path); return 0; }
    if (fscanf(sf, "%127s", want_hex) != 1) { fclose(sf); remove(sum_path); return 0; }
    fclose(sf);
    remove(sum_path);

    /* Hash the artifact in-process (#2322). Shelling out to sha256sum /
     * shasum went through system(), which on Windows is cmd.exe: MSYS's
     * /usr/bin is not on its PATH, no hasher was found, and every binary
     * package was refused as unverifiable. */
    char got_hex[65];
    if (ae_sha256_file_hex(archive, got_hex) != 0) {
        fprintf(stderr, "error: cannot read %s to verify its checksum\n", archive);
        return -1;
    }
    return (strcasecmp(want_hex, got_hex) == 0) ? 1 : -1;
}

/* Binary-package path (bare per-triple shared lib + a released aether.toml).
 *
 * A publisher that ships loose per-triple libs (libfoo-<tag>-<triple>.so /
 * .dylib / .dll) instead of a source tree can attach the release's own
 * `aether.toml` as a normal asset. That manifest DECLARES the shape: a
 * `[package] binary = "<stem>"` key names the shared-lib stem, and its
 * `modules = "."` (the root export) puts the installed lib on the search path
 * so the binary-import prepass fires.
 *
 * `ae add` fetches the aether.toml first. If it carries a `binary` key, this is
 * a binary package: build `<stem>-<tag>-<triple><ext>`, fetch + verify it, and
 * install the lib + the aether.toml into pkg_dir. Deterministic, by name, no
 * `--options` and NO fallback ladder — the manifest declaring `binary` is the
 * single signal. If there is no aether.toml, or it has no `binary` key, this is
 * not a binary package and the caller carries on with the archive path (that is
 * the manifest saying "not a binary package", not a guess by priority order).
 *
 * Returns  1  installed as a binary package,
 *          0  not a binary package (no toml / no `binary` key) — try archive,
 *         -1  it IS a binary package but the fetch/checksum failed — fatal,
 *             do not silently fall through to a different install shape.
 */
static int ae_try_binary_package(const char* package, const char* tag,
                                 const char* triple, const char* url_base,
                                 const char* tmp_dir, const char* pkg_dir,
                                 int foreign_target) {
    /* 1. Fetch the released aether.toml (a normal named asset). */
    char toml_url[2048], toml_tmp[1024];
    if (ae_sprintf(toml_url, sizeof(toml_url), "%s/aether.toml", url_base) != 0 ||
        ae_sprintf(toml_tmp, sizeof(toml_tmp), "%s/aether.toml", tmp_dir) != 0) {
        return 0;
    }
    remove(toml_tmp);
    if (ae_download(toml_url, toml_tmp) != 0 || !path_exists(toml_tmp)) {
        return 0;   /* no released aether.toml → not this path */
    }

    /* 2. Does it declare a binary package? Read `[package] binary`. */
    TomlDocument* doc = toml_parse_file(toml_tmp);
    if (!doc) { remove(toml_tmp); return 0; }
    const char* stem_raw = toml_get_value(doc, "package", "binary");
    if (!stem_raw || !*stem_raw) {
        toml_free_document(doc);
        remove(toml_tmp);
        return 0;   /* an aether.toml, but not a binary package */
    }
    /* The stem names a file in pkg_dir and the module a consumer imports: a
     * plain name. It comes from the fetched manifest, so `../x` or `a/b`
     * would have installed the library outside the package's directory. */
    int stem_ok = strlen(stem_raw) < 256 && stem_raw[0] != '.';
    for (const char* c = stem_raw; stem_ok && *c; c++)
        stem_ok = isalnum((unsigned char)*c) || *c == '_' || *c == '-' || *c == '.';
    if (!stem_ok) {
        fprintf(stderr, "Error: binary package %s names its library '%s', which is not a plain "
                        "file name; refusing to install it.\n", package, stem_raw);
        toml_free_document(doc);
        remove(toml_tmp);
        return -1;
    }
    char stem[256];
    snprintf(stem, sizeof(stem), "%s", stem_raw);
    toml_free_document(doc);

    /* 3. Name the lib asset for the requested triple: <stem>-<tag>-<triple><ext>.
     * The extension follows the TRIPLE's OS (not the host's), so `--target
     * macos-arm64` on a Linux host names `<stem>-<tag>-macos-arm64.dylib`. */
    const char* ext = ae_shlib_ext_for_triple(triple);
    char lib_asset[512], lib_url[2048], lib_path[1024];
    if (ae_sprintf(lib_asset, sizeof(lib_asset), "%s-%s-%s%s", stem, tag, triple, ext) != 0 ||
        ae_sprintf(lib_url, sizeof(lib_url), "%s/%s", url_base, lib_asset) != 0 ||
        ae_sprintf(lib_path, sizeof(lib_path), "%s/%s", tmp_dir, lib_asset) != 0) {
        remove(toml_tmp);
        return 0;
    }
    remove(lib_path);
    if (ae_download(lib_url, lib_path) != 0 || !path_exists(lib_path)) {
        /* The manifest declared a binary package but the requested platform's
         * lib is not published — a real error, not a reason to try a source
         * archive that would land the uncompilable tree. */
        fprintf(stderr,
            "Error: %s declares a binary package but publishes no %s for %s.\n",
            package, lib_asset, foreign_target ? triple : "this host");
        remove(toml_tmp);
        return -1;
    }
    printf("Found binary package %s\n", lib_asset);

    /* 4. Verify the lib against its published .sha256. A binary package REQUIRES
     * the checksum — stricter than the archive path (which warns and installs
     * unverified on a missing sum), because this is a raw executable shared
     * library downloaded over the network: refusing an unverifiable one is the
     * right supply-chain default (aether#2105). A mismatch is fatal on both
     * paths. */
    int v = ae_verify_sha256(lib_path, url_base, lib_asset, tmp_dir);
    if (v < 0) {
        fprintf(stderr, "Error: checksum MISMATCH for %s — refusing to install.\n", lib_asset);
        remove(lib_path); remove(toml_tmp);
        return -1;
    }
    if (v == 0) {
        fprintf(stderr,
            "Error: binary package %s publishes no %s.sha256 — refusing to install an\n"
            "       unverified shared library. Ask the publisher to attach the checksum.\n",
            package, lib_asset);
        remove(lib_path); remove(toml_tmp);
        return -1;
    }
    printf("Checksum verified.\n");

    /* 5. Install the lib + the aether.toml into pkg_dir. The lib is staged under
     * `<stem><ext>` (dropping the -<tag>-<triple> the ASSET name carries), because
     * the binary-import resolver (ae_find_binimport_so) only probes for
     * `lib<mod><ext>` and `<mod><ext>` on the search path — the full versioned
     * asset name never matches, so `import <mod>` would not resolve. The consumer
     * imports the stem, so `<stem><ext>` is the resolver-visible name (it matches
     * the `<mod><ext>` probe, and the `lib<mod><ext>` probe when the stem carries
     * the `lib` prefix). The aether.toml's modules="." puts pkg_dir on the path. */
    mkdirs(pkg_dir);
    char lib_dest[2048], toml_dest[2048], target_dest[2048];
    if (ae_sprintf(lib_dest, sizeof(lib_dest), "%s/%s%s", pkg_dir, stem, ext) != 0 ||
        ae_sprintf(toml_dest, sizeof(toml_dest), "%s/aether.toml", pkg_dir) != 0 ||
        ae_sprintf(target_dest, sizeof(target_dest), "%s/.aether-binary-target", pkg_dir) != 0) {
        remove(lib_path); remove(toml_tmp);
        return -1;
    }
    /* copy_file preserves the source mode (keeps the .so executable bit) and
     * works across filesystems (tmp and pkg_dir may differ); then drop the
     * temps. Returns 1 on success. */
    if (!copy_file(lib_path, lib_dest) || !copy_file(toml_tmp, toml_dest)) {
        fprintf(stderr, "Error: could not install binary package into %s.\n", pkg_dir);
        remove(lib_path); remove(toml_tmp);
        remove(lib_dest); remove(toml_dest);   /* leave nothing half-installed */
        return -1;
    }
#ifdef __APPLE__
    /* A dylib carries its own name (its install_name), which the producer's
     * link gave it: `@rpath/libgreetlib.so` when aeb built it as
     * libgreetlib.so and staged it as greetlib-<tag>-macos-arm64.dylib. A
     * consumer linked against it recorded that name and dyld looked for a
     * file that was never installed. It is installed as <stem>.dylib, so that
     * is its name now; the rewrite invalidates the ad-hoc signature, so it is
     * signed again (as `ae build` does after its own rewrite). A foreign
     * target's library is left as it came. */
    if (strcmp(ext, ".dylib") == 0) {
        char* id = ae_path_printf("@rpath/%s%s", stem, ext);
        char* argv_id[] = {"install_name_tool", "-id", id, lib_dest, NULL};
        if (ae_spawn(argv_id, 1, NULL, 0) != 0)
            fprintf(stderr, "Warning: install_name_tool could not name %s %s; a program "
                            "linked against it may not load it.\n", lib_dest, id);
        free(id);
        macos_prepare_binary(lib_dest);
    }
#endif
#ifndef _WIN32
    /* An ELF library carries its own name as well, its soname, and a program
     * linked against it looks for a file of that name: the one it was built
     * under is there too. */
    AeElfDynamic elf;
    if (ae_elf_dynamic(lib_dest, &elf) && elf.soname[0] && !strchr(elf.soname, '/')) {
        char* own = ae_path_printf("%s/%s", pkg_dir, elf.soname);
        char* file = ae_path_printf("%s%s", stem, ext);
        if (strcmp(elf.soname, file) != 0 && !path_exists(own) && symlink(file, own) != 0)
            fprintf(stderr, "Warning: could not make %s; a program linked against the package "
                            "may not find it.\n", own);
        free(file);
        free(own);
    }
#endif
    /* A cache hit must not turn --target musl into success with previously
     * installed glibc bytes (or let a native add reuse a foreign package). */
    FILE* target_file = fopen(target_dest, "w");
    int recorded = 0;
    if (target_file) {
        recorded = fprintf(target_file, "%s\n", triple) > 0;
        if (fclose(target_file) != 0) recorded = 0;
    }
    if (!recorded) {
        fprintf(stderr, "Error: could not record binary target in %s.\n", pkg_dir);
        remove(lib_path); remove(toml_tmp);
        remove(lib_dest); remove(toml_dest); remove(target_dest);
        return -1;
    }
    remove(lib_path); remove(toml_tmp);
    printf("Installed %s@%s as a binary package.\n", package, tag);
    return 1;
}

/* The package cache has one installed target per package. Preserve those
 * bytes on an incompatible request instead of silently reusing or replacing
 * them. Pre-#3073 binary caches have no target record and must be refetched. */
static int ae_check_cached_binary_target(const char* pkg_dir, const char* target) {
    char manifest[2048], marker[2048], git_dir[2048], record[2112];
    snprintf(git_dir, sizeof(git_dir), "%s/.git", pkg_dir);
    snprintf(record, sizeof(record), "%s.fetched", pkg_dir);
    snprintf(manifest, sizeof(manifest), "%s/aether.toml", pkg_dir);
    snprintf(marker, sizeof(marker), "%s/.aether-binary-target", pkg_dir);
    TomlDocument* doc = toml_parse_file(manifest);
    const char* binary = doc ? toml_get_value(doc, "package", "binary") : NULL;
    /* A source package may itself declare a release binary in its manifest.
     * The record a source fetch keeps beside it (#1362), or the .git of a
     * clone from before, identifies it as a source cache. */
    int is_binary = binary && *binary && !path_exists(record) &&
                    !dir_exists(git_dir) && !path_exists(git_dir);
    if (doc) toml_free_document(doc);
    if (!is_binary && !target) return 0;  /* ordinary source cache */

    const char* wanted = target ? target : ae_host_triple();
    char installed[256] = "";
    FILE* f = is_binary ? fopen(marker, "r") : NULL;
    if (f) {
        if (!fgets(installed, sizeof(installed), f)) installed[0] = '\0';
        fclose(f);
        installed[strcspn(installed, "\r\n")] = '\0';
    }
    if (is_binary && wanted && *installed && strcmp(installed, wanted) == 0) return 0;
    fprintf(stderr,
        "Error: cached package %s has target %s; requested %s.\n"
        "       Use a separate HOME for each target, or remove this cached package\n"
        "       and run ae add again to fetch and verify the requested binary.\n",
        pkg_dir, is_binary ? (*installed ? installed : "unknown (legacy binary cache)") : "source",
        wanted ? wanted : "unsupported host");
    return -1;
}

/* Try to install <package>@<version> from a published release asset.
 * Returns 1 when the package was installed from an artifact, 0 when no
 * matching artifact exists (caller fetches the source archive). */
static int ae_try_release_asset(const char* package, const char* version,
                                const char* pkg_dir, const char* target) {
    /* `target` (from --target <triple>) fetches a FOREIGN platform's binary
     * package instead of the host's; NULL means "this host". */
    int foreign = (target != NULL);
    const char* triple = target ? target : ae_host_triple();
    if (!triple) return 0;              /* unpublished host → clone */
    if (!version) return 0;             /* artifacts are per-tag */

    const char* repo = ae_pkg_basename(package);

    /* Normalise to the tag spelling releases use (v-prefixed). */
    char tag[128];
    if (version[0] == 'v') snprintf(tag, sizeof(tag), "%s", version);
    else                   snprintf(tag, sizeof(tag), "v%s", version);

    /* AE_RELEASE_BASE_URL overrides the forge origin: it replaces the
     * "https://<package>" prefix, so an internal mirror or an air-gapped
     * file:// tree can serve the same asset layout. It is also what makes
     * this path testable without reaching the public internet. */
    char url_base[1536];
    const char* origin = getenv("AE_RELEASE_BASE_URL");
    if (origin && *origin) {
        snprintf(url_base, sizeof(url_base),
                 "%s/%s/releases/download/%s", origin, package, tag);
    } else {
        snprintf(url_base, sizeof(url_base),
                 "https://%s/releases/download/%s", package, tag);
    }

    char tmp_dir[1024];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/.aether/tmp", get_home_dir());
    mkdirs(tmp_dir);

    /* Binary-package path first: a released aether.toml with a `binary` key is
     * the explicit, declared signal (no fallback ladder — see the function). A
     * 0 means "not a binary package"; carry on to the archive path below. */
    int bp = ae_try_binary_package(package, tag, triple, url_base, tmp_dir, pkg_dir, foreign);
    if (bp != 0) return bp;             /* 1 installed, -1 fatal */

    /* --target names a FOREIGN platform's binary. A host source archive
     * would build the WRONG platform, so with an explicit target the
     * binary package is the only correct path: fail rather than fall through. */
    if (foreign) {
        fprintf(stderr,
            "Error: %s is not a binary package (no [package] binary in its released\n"
            "       aether.toml), so there is nothing to fetch for --target %s.\n",
            package, target);
        return -1;
    }

    /* tar.gz first (the POSIX default), then zip (what the Windows
     * releases publish). */
    const char* exts[2] = { "tar.gz", "zip" };
    for (int i = 0; i < 2; i++) {
        char asset[512], url[2048], archive[1024];
        if (ae_sprintf(asset, sizeof(asset), "%s-%s-%s.%s", repo, tag, triple, exts[i]) != 0 ||
            ae_sprintf(url, sizeof(url), "%s/%s", url_base, asset) != 0 ||
            ae_sprintf(archive, sizeof(archive), "%s/%s", tmp_dir, asset) != 0) {
            continue;               /* cannot name this artifact; try the next */
        }

        if (ae_download(url, archive) != 0 || !path_exists(archive)) {
            continue;                   /* no such asset — try the next */
        }
        printf("Found release artifact %s\n", asset);

        int v = ae_verify_sha256(archive, url_base, asset, tmp_dir);
        if (v < 0) {
            fprintf(stderr, "Error: checksum MISMATCH for %s — refusing to install.\n", asset);
            remove(archive);
            return -1;                  /* fatal: do NOT fall back */
        }
        if (v == 0) {
            fprintf(stderr, "Warning: %s publishes no .sha256 — installing unverified.\n", asset);
        } else {
            printf("Checksum verified.\n");
        }

        mkdirs(pkg_dir);
        if (ae_extract(archive, pkg_dir) != 0) {
            fprintf(stderr, "Error: could not unpack %s.\n", asset);
            remove(archive);
            return -1;
        }
        remove(archive);
        printf("Installed %s@%s from release artifact.\n", package, tag);
        return 1;
    }
    return 0;                            /* nothing published for us */
}

/* Remove a half-installed package. A failed `ae add` must leave nothing
 * resolvable at the final cache path (report: ae-add-tag-pin-fails). Mirrors
 * the rm -rf idiom used in ae_cache.c / ae_version.c, with the Windows arm. */
static void ae_add_rmrf(const char* dir) {
    /* cmd's rmdir reports a missing directory; nothing to remove is fine. */
    if (!dir || !*dir || !dir_exists(dir)) return;
    char cmd[1200];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "rmdir /s /q \"%s\"", dir);
#else
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir);
#endif
    if (system(cmd) != 0) { /* best-effort */ }
}

/* ---- Fetching a package's source (#1362) ---------------------------------
 *
 * `ae add` takes a package's source as the archive every forge serves for a
 * tag or for its default branch, and needs no git. ae-fetch (tools/ae-fetch,
 * an Aether program) fetches it with std.http, unpacks it with std.tar and
 * hashes the tree. The hash is the package's identity, Zig's model: the URL
 * is one place to get bytes that match it. aether.toml's [dependency-hashes]
 * records it, a later `ae add` (another machine, an emptied cache) must get
 * the same tree, and a build refuses an installed package that is not the
 * tree the manifest pins (dep_graph_enqueue). docs/package-fetching.md has
 * the design. */

/* A package name is <host>/<owner>/.../<repo>: shell-safe characters, a
 * host with a dot in it, every component non-empty and neither `.` nor `..`
 * (#3304). It names a directory under ~/.aether/packages that `ae add
 * --update` replaces, so it must never reach outside. */
static int ae_package_name_ok(const char* package) {
    if (!is_safe_shell_arg(package) || strchr(package, '@')) return 0;
    const char* slash = strchr(package, '/');
    if (!slash || !memchr(package, '.', (size_t)(slash - package))) return 0;
    const char* p = package;
    for (;;) {
        const char* end = strchr(p, '/');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == 0) return 0;
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!end) return 1;
        p = end + 1;
    }
}

/* A version is a tag name: letters, digits, `.`, `-`, `_` and `+`, and not
 * `.` or `..`. It goes into a URL and into aether.toml, and the version
 * manager (ae_version.c) checks every release tag against it before one
 * reaches a path or a shell or PowerShell command line (#3744). */
int ae_version_ok(const char* v) {
    if (!v || !*v || strlen(v) > 100) return 0;
    for (const char* p = v; *p; p++) {
        if (isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == '_' || *p == '+') continue;
        return 0;
    }
    return strcmp(v, ".") != 0 && strcmp(v, "..") != 0;
}

/* `v1.2.0` and `1.2.0` are one version: `ae add` has always taken both. */
static int ae_same_version(const char* a, const char* b) {
    if (a[0] == 'v' && isdigit((unsigned char)a[1])) a++;
    if (b[0] == 'v' && isdigit((unsigned char)b[1])) b++;
    return strcmp(a, b) == 0;
}

/* Is `v` a full commit id: 40 hex digits (SHA-1), or 64 (SHA-256)? A short
 * one is not taken for a commit: it may come to name two, and a tag can be
 * spelled the same. */
static int ae_version_is_commit(const char* v) {
    size_t n = v ? strspn(v, "0123456789abcdefABCDEF") : 0;
    return (n == 40 || n == 64) && v[n] == '\0';
}

/* The package fetcher: AE_FETCH when set, else the one this toolchain built
 * from the fetcher's source, built now when it has not been. Every install
 * ships the source (share/aether/tools/ae-fetch/main.ae), not a binary per
 * platform, and the build is keyed as `ae run`'s cache is (the source, what
 * it imports, the compiler, the runtime), so the fetcher is never older
 * than the std it is built from. 0 with the program's path in `out`, else -1
 * with the reason printed. */
static int ae_fetch_tool(char* out, size_t osz) {
    const char* env = getenv("AE_FETCH");
    if (env && *env) {
        snprintf(out, osz, "%s", env);
        return 0;
    }
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) {
        fprintf(stderr, "Error: cannot read the working directory\n");
        return -1;
    }
    char src[2200];
    const char* sub = tc.dev_mode ? "tools/ae-fetch/main.ae" : "share/aether/tools/ae-fetch/main.ae";
    if (path_is_absolute_any(tc.root)) snprintf(src, sizeof(src), "%s/%s", tc.root, sub);
    else snprintf(src, sizeof(src), "%s/%s/%s", cwd, tc.root, sub);
    if (!path_exists(src)) {
        fprintf(stderr,
            "Error: the package fetcher's source is missing: %s\n"
            "       This install is incomplete; reinstall Aether.\n", src);
        return -1;
    }
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s/.aether/tools", get_home_dir());
    mkdirs(dir);
    unsigned long long key = compute_cache_key(src, NULL, "O2", "ae-fetch");
    snprintf(out, osz, "%s/ae-fetch-%016llx" EXE_EXT, dir, key);
    if (key && path_exists(out)) return 0;

    /* Built in a directory with a manifest of its own: `ae build` reads the
     * manifest it finds walking up from the working directory, and the
     * project's (its [dependencies], its [build] defines) is not the
     * fetcher's. */
    char work[1200], manifest[1300];
    snprintf(work, sizeof(work), "%s/build", dir);
    mkdirs(work);
    snprintf(manifest, sizeof(manifest), "%s/aether.toml", work);
    if (!path_exists(manifest)) {
        FILE* m = fopen(manifest, "w");
        if (m) {
            fputs("[package]\nname = \"ae-fetch\"\n", m);
            fclose(m);
        }
    }
    char self[1200];
    if (!get_exe_path(self, sizeof(self))) {
        fprintf(stderr, "Error: cannot locate this ae to build the package fetcher\n");
        return -1;
    }
    char tmp_base[1300], tmp_path[1320];
    snprintf(tmp_base, sizeof(tmp_base), "%s/ae-fetch-%016llx.%d", dir, key, (int)getpid());
    snprintf(tmp_path, sizeof(tmp_path), "%s" EXE_EXT, tmp_base);
    if (chdir(work) != 0) {
        fprintf(stderr, "Error: cannot enter %s to build the package fetcher\n", work);
        return -1;
    }
    printf("Building the package fetcher (once per toolchain)...\n");
    fflush(stdout);
    char* argv[] = { self, (char*)"build", src, (char*)"-o", tmp_base, NULL };
    int rc = ae_spawn(argv, 2, NULL, 0);
    if (chdir(cwd) != 0) {
        fprintf(stderr, "Error: cannot return to %s\n", cwd);
        remove(tmp_path);
        return -1;
    }
    if (rc != 0 || !path_exists(tmp_path)) {
        fprintf(stderr, "Error: the package fetcher did not build from %s\n", src);
        remove(tmp_path);
        return -1;
    }
    /* The build wrote the source's dependency manifest, so the key is now
     * the one the next lookup computes (as `ae run` publishes, #1882). No
     * key (a source the key walk could not read whole): this build is used
     * once, under its own name, rather than published as current. */
    key = compute_cache_key(src, NULL, "O2", "ae-fetch");
    if (!key) {
        snprintf(out, osz, "%s", tmp_path);
        return 0;
    }
    snprintf(out, osz, "%s/ae-fetch-%016llx" EXE_EXT, dir, key);
    if (cache_publish(tmp_path, out) != 0) {
        fprintf(stderr, "Error: cannot install the package fetcher at %s\n", out);
        remove(tmp_path);
        return -1;
    }
    return 0;
}

/* Appends one formatted URL to `urls`, when there is room. */
static void ae_url_push(char urls[][1600], int* n, int max, const char* fmt, ...) {
    if (*n >= max) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(urls[*n], 1600, fmt, ap);
    va_end(ap);
    (*n)++;
}

static int ae_host_is_gitlab(const char* host) {
    return strcmp(host, "gitlab.com") == 0 || strncmp(host, "gitlab.", 7) == 0;
}

static int ae_host_is_gitea(const char* host) {
    return strcmp(host, "codeberg.org") == 0 || strcmp(host, "gitea.com") == 0 ||
           strncmp(host, "gitea.", 6) == 0 || strncmp(host, "forgejo.", 8) == 0;
}

/* The URLs that serve `package`'s source archive for `ref`, a tag, a full
 * commit id or "HEAD" (the default branch), in each forge's own layout. AE_RELEASE_BASE_URL
 * names a mirror instead, laid out as <mirror>/<package>/archive/<ref>.tar.gz
 * (Gitea's layout): an internal mirror, an air-gapped file:// tree, a test's
 * fixture. A host the table does not know gets Gitea's layout, then
 * GitLab's. */
static void ae_archive_urls(const char* package, const char* ref,
                            char urls[][1600], int* n, int max) {
    const char* mirror = getenv("AE_RELEASE_BASE_URL");
    if (mirror && *mirror) {
        ae_url_push(urls, n, max, "%s/%s/archive/%s.tar.gz", mirror, package, ref);
        return;
    }
    const char* slash = strchr(package, '/');
    char host[256];
    snprintf(host, sizeof(host), "%.*s", (int)(slash - package), package);
    const char* path = slash + 1;
    const char* repo = ae_pkg_basename(package);
    if (strcmp(host, "github.com") == 0) {
        if (strcmp(ref, "HEAD") == 0 || ae_version_is_commit(ref))
            ae_url_push(urls, n, max, "https://codeload.github.com/%s/tar.gz/%s", path, ref);
        else
            ae_url_push(urls, n, max, "https://codeload.github.com/%s/tar.gz/refs/tags/%s", path, ref);
    } else if (strcmp(host, "bitbucket.org") == 0) {
        ae_url_push(urls, n, max, "https://bitbucket.org/%s/get/%s.tar.gz", path, ref);
    } else if (ae_host_is_gitlab(host)) {
        ae_url_push(urls, n, max, "https://%s/%s/-/archive/%s/%s-%s.tar.gz", host, path, ref, repo, ref);
    } else {
        ae_url_push(urls, n, max, "https://%s/%s/archive/%s.tar.gz", host, path, ref);
        if (!ae_host_is_gitea(host))
            ae_url_push(urls, n, max, "https://%s/%s/-/archive/%s/%s-%s.tar.gz", host, path, ref, repo, ref);
    }
}

/* Where `package`'s forge lists its tags, newest first where the forge
 * sorts them: <mirror>/<package>/tags.json under AE_RELEASE_BASE_URL. */
static void ae_tags_url(const char* package, char* out, size_t osz) {
    const char* mirror = getenv("AE_RELEASE_BASE_URL");
    if (mirror && *mirror) {
        snprintf(out, osz, "%s/%s/tags.json", mirror, package);
        return;
    }
    const char* slash = strchr(package, '/');
    char host[256];
    snprintf(host, sizeof(host), "%.*s", (int)(slash - package), package);
    const char* path = slash + 1;
    if (strcmp(host, "github.com") == 0) {
        snprintf(out, osz, "https://api.github.com/repos/%s/tags?per_page=100", path);
    } else if (strcmp(host, "bitbucket.org") == 0) {
        snprintf(out, osz, "https://api.bitbucket.org/2.0/repositories/%s/refs/tags?pagelen=100&sort=-name", path);
    } else if (ae_host_is_gitlab(host)) {
        /* GitLab names a project by its URL-encoded path. */
        char enc[1024];
        size_t w = 0;
        for (const char* p = path; *p && w + 4 < sizeof(enc); p++) {
            if (*p == '/') { memcpy(enc + w, "%2F", 3); w += 3; }
            else enc[w++] = *p;
        }
        enc[w] = '\0';
        snprintf(out, osz, "https://%s/api/v4/projects/%s/repository/tags?per_page=100", host, enc);
    } else {
        snprintf(out, osz, "https://%s/api/v1/repos/%s/tags?limit=50", host, path);
    }
}

/* Prints the `error` of a failed fetch's record, every line of it. */
static void ae_fetch_print_error(const char* record) {
    FILE* f = fopen(record, "r");
    if (!f) {
        fprintf(stderr, "       (the fetcher left no reason)\n");
        return;
    }
    char line[2048];
    int on = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!on && strncmp(line, "error ", 6) == 0) {
            on = 1;
            fprintf(stderr, "       %s", line + 6);
        } else if (on) {
            fprintf(stderr, "       %s", line);
        }
    }
    fclose(f);
}

/* Prints the tags `package`'s forge lists, for a version that was not
 * found. */
static void ae_fetch_print_tags(const char* tool, const char* package, const char* record) {
    char url[1600];
    ae_tags_url(package, url, sizeof(url));
    char* argv[] = { (char*)tool, (char*)"tags", (char*)record, url, NULL };
    remove(record);
    fprintf(stderr, "Available versions:\n");
    if (ae_spawn(argv, 1, NULL, 0) != 0) {
        fprintf(stderr, "  (the tag list at %s could not be read)\n", url);
        ae_fetch_print_error(record);
        remove(record);
        return;
    }
    FILE* f = fopen(record, "r");
    int shown = 0;
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && shown < 20) {
            if (strncmp(line, "tag ", 4) != 0) continue;
            fprintf(stderr, "  %s", line + 4);
            shown++;
        }
        fclose(f);
    }
    if (shown == 0) fprintf(stderr, "  (none)\n");
    remove(record);
}

/* Fetches `package` at `version` (NULL: its default branch) into `dest`,
 * which must not exist, trying the v-prefixed tag and then the bare one, as
 * `ae add` always has. A full commit id is asked for as that commit. 0 with ae-fetch's record (url, hash) at `record`;
 * else -1, the record holding the reason and nothing at `dest`. */
static int ae_fetch_source(const char* tool, const char* package, const char* version,
                           const char* dest, const char* record) {
    char urls[8][1600];
    int n = 0;
    if (version && ae_version_is_commit(version)) {
        ae_archive_urls(package, version, urls, &n, 8);
    } else if (version) {
        const char* bare = (version[0] == 'v') ? version + 1 : version;
        char vtag[128];
        snprintf(vtag, sizeof(vtag), "v%s", bare);
        ae_archive_urls(package, vtag, urls, &n, 8);
        ae_archive_urls(package, bare, urls, &n, 8);
    } else {
        ae_archive_urls(package, "HEAD", urls, &n, 8);
    }
    char* argv[16];
    int a = 0;
    argv[a++] = (char*)tool;
    argv[a++] = (char*)"get";
    argv[a++] = (char*)dest;
    argv[a++] = (char*)record;
    for (int i = 0; i < n; i++) argv[a++] = urls[i];
    argv[a] = NULL;
    remove(record);
    return ae_spawn(argv, 0, NULL, 0) == 0 ? 0 : -1;
}

/* Replaces `path` with `tmp`, also where the platform's rename will not
 * replace a file that exists. */
int ae_replace_file(const char* tmp, const char* path) {
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(tmp, path);
#endif
}

/* Sets `"key" = "value"` in `[section]` of the manifest at `path`, keeping
 * every other byte: the key's line is replaced when the section has it (the
 * key bare or quoted), else a line is added after the section's last entry,
 * and the section is appended when the manifest has none. Written beside the
 * manifest and moved over it. 0, or -1 with the reason printed. */
static int ae_manifest_set(const char* path, const char* section,
                           const char* key, const char* value) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: Could not read %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        fprintf(stderr, "Error: Could not read %s\n", path);
        return -1;
    }
    char* buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "Error: Out of memory\n");
        return -1;
    }
    size_t len = fread(buf, 1, (size_t)sz, f);
    buf[len] = '\0';
    fclose(f);

    size_t klen = strlen(key);
    long key_start = -1, key_end = -1;  /* the key's line, newline included */
    long insert_at = -1;                /* after the section's last entry */
    int in_section = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && buf[eol] != '\n') eol++;
        size_t next = (eol < len) ? eol + 1 : eol;
        const char* p = buf + pos;
        while (p < buf + eol && (*p == ' ' || *p == '\t')) p++;
        if (p < buf + eol && *p == '[') {
            if (in_section) break;          /* the next section begins */
            const char* name = p + 1;
            const char* close = memchr(name, ']', (size_t)(buf + eol - name));
            in_section = name[0] != '[' && close &&
                         (size_t)(close - name) == strlen(section) &&
                         strncmp(name, section, strlen(section)) == 0;
            if (in_section) insert_at = (long)next;
        } else if (in_section && p < buf + eol && *p != '#' && *p != '\r') {
            const char* k = p;
            size_t kl;
            if (*k == '"') {
                k++;
                const char* q = memchr(k, '"', (size_t)(buf + eol - k));
                kl = q ? (size_t)(q - k) : 0;
            } else {
                kl = 0;
                while (k + kl < buf + eol && k[kl] != '=' && k[kl] != ' ' && k[kl] != '\t') kl++;
            }
            if (kl == klen && strncmp(k, key, klen) == 0) {
                key_start = (long)pos;
                key_end = (long)next;
            }
            insert_at = (long)next;
        }
        pos = next;
    }

    char line[1200];
    snprintf(line, sizeof(line), "\"%s\" = \"%s\"\n", key, value);
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    FILE* o = fopen(tmp, "wb");
    if (!o) {
        free(buf);
        fprintf(stderr, "Error: Could not write %s\n", tmp);
        return -1;
    }
    if (key_start >= 0) {
        fwrite(buf, 1, (size_t)key_start, o);
        fputs(line, o);
        fwrite(buf + key_end, 1, len - (size_t)key_end, o);
    } else if (insert_at >= 0) {
        fwrite(buf, 1, (size_t)insert_at, o);
        if (insert_at > 0 && buf[insert_at - 1] != '\n') fputc('\n', o);
        fputs(line, o);
        fwrite(buf + insert_at, 1, len - (size_t)insert_at, o);
    } else {
        fwrite(buf, 1, len, o);
        if (len > 0 && buf[len - 1] != '\n') fputc('\n', o);
        fprintf(o, "\n[%s]\n", section);
        fputs(line, o);
    }
    free(buf);
    if (fclose(o) != 0 || ae_replace_file(tmp, path) != 0) {
        remove(tmp);
        fprintf(stderr, "Error: Could not write %s\n", path);
        return -1;
    }
    return 0;
}

/* Records `package` in aether.toml: its version under [dependencies] and,
 * for a source package, its tree's hash under [dependency-hashes]. `listed`
 * and `pinned` are what the manifest said before ("" for nothing). */
static int ae_add_record(const char* package, const char* version, const char* listed,
                         const char* pinned, const char* hash) {
    const char* value = version ? version : "latest";
    int updated = 0;
    if (!listed[0] || !ae_same_version(listed, value)) {
        if (ae_manifest_set("aether.toml", "dependencies", package, value) != 0) return 1;
        updated = listed[0] != '\0';
    }
    if (hash && hash[0] && strcmp(hash, pinned) != 0) {
        if (ae_manifest_set("aether.toml", "dependency-hashes", package, hash) != 0) return 1;
        printf("Pinned %s %s\n", package, hash);
    }
    if (!listed[0]) printf("Added %s to dependencies.\n", package);
    else if (updated) printf("Updated %s to %s.\n", package, value);
    else printf("Already in dependencies.\n");
    return 0;
}

static int cmd_add(int argc, char** argv) {
    if (argc < 1 || argv[0][0] == '-') {
        add_usage(stderr);
        return 1;
    }

    /* --source takes the source archive even when a release artifact is
     * published (#1360). --target <triple> fetches a FOREIGN platform's
     * binary package instead of the host's (for cross-platform bundling /
     * release CI). --update moves a dependency aether.toml already pins: to
     * the version given, else to what its version (or its default branch)
     * holds now (#1362). */
    bool force_source = false;
    bool update = false;
    const char* target = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--source") == 0) {
            force_source = true;
        } else if (strcmp(argv[i], "--update") == 0) {
            update = true;
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            target = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        }
    }
    if (force_source && target) {
        fprintf(stderr, "Error: --source and --target are mutually exclusive "
                        "(--source fetches the source; --target fetches a binary).\n");
        return 1;
    }
    if (target && !*target) {
        fprintf(stderr, "Error: --target needs a release triple, e.g. --target macos-arm64.\n");
        return 1;
    }

    // Parse package@version
    char pkg_buf[1024];
    strncpy(pkg_buf, argv[0], sizeof(pkg_buf) - 1);
    pkg_buf[sizeof(pkg_buf) - 1] = '\0';

    const char* req_version = NULL;
    char* at = strchr(pkg_buf, '@');
    if (at) {
        *at = '\0';
        req_version = at + 1;
    }
    const char* package = pkg_buf;

    if (!path_exists("aether.toml")) {
        fprintf(stderr, "Error: No aether.toml found. Run 'ae init <name>' first.\n");
        return 1;
    }

    // A forge path (host.tld/user/repo): GitHub, GitLab, Bitbucket,
    // Codeberg, self-hosted Gitea, Forgejo or GitLab.
    if (!ae_package_name_ok(package)) {
        fprintf(stderr, "Error: '%s' is not a package path.\n", package);
        fprintf(stderr, "Format: ae add <host>/<user>/<repo>[@version]\n");
        fprintf(stderr, "Examples:\n");
        fprintf(stderr, "  ae add github.com/user/repo\n");
        fprintf(stderr, "  ae add gitlab.com/user/repo@v1.0.0\n");
        fprintf(stderr, "  ae add codeberg.org/user/repo\n");
        return 1;
    }
    if (req_version && !ae_version_ok(req_version)) {
        fprintf(stderr, "Error: '%s' is not a version: a tag name or a full commit id, of letters, digits, '.', '-', '_' and '+'.\n",
                req_version);
        return 1;
    }

    /* What the manifest already says about the package. */
    char listed[128] = "", pinned[160] = "";
    TomlDocument* mdoc = toml_parse_file("aether.toml");
    const char* lv = ae_manifest_value(mdoc, "dependencies", package);
    const char* pv = ae_manifest_value(mdoc, "dependency-hashes", package);
    if (lv) snprintf(listed, sizeof(listed), "%s", lv);
    if (pv) snprintf(pinned, sizeof(pinned), "%s", pv);
    if (mdoc) toml_free_document(mdoc);

    /* The version to install: the one asked for, else the one aether.toml
     * names, so a fresh machine installing a project's dependencies gets the
     * versions the project pins rather than each default branch. "latest"
     * is the default branch. */
    const char* version = req_version;
    if (!version && listed[0] && strcmp(listed, "latest") != 0) {
        if (!ae_version_ok(listed)) {
            fprintf(stderr,
                "Error: aether.toml names %s at '%s', which is not a version (a tag name).\n"
                "       Give one: ae add %s@<version> --update\n", package, listed, package);
            return 1;
        }
        version = listed;
    }
    if (req_version && listed[0] && !ae_same_version(req_version, listed) && !update) {
        fprintf(stderr,
            "Error: aether.toml pins %s at %s.\n"
            "       To move it to %s: ae add %s@%s --update\n",
            package, listed, req_version, package, req_version);
        return 1;
    }
    if (target && !version) {
        fprintf(stderr, "Error: --target fetches a release's binary package; name the release: %s@<version>\n",
                package);
        return 1;
    }
    const char* want = version ? version : "latest";

    printf("Adding %s%s%s...\n", package, version ? "@" : "", version ? version : "");
    fflush(stdout);

    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.aether/packages", get_home_dir());
    char pkg_dir[1024], record[1100];
    snprintf(pkg_dir, sizeof(pkg_dir), "%.511s/%.511s", cache_dir, package);
    snprintf(record, sizeof(record), "%s.fetched", pkg_dir);

    if (dir_exists(pkg_dir) && ae_check_cached_binary_target(pkg_dir, target) != 0) return 1;

    if (dir_exists(pkg_dir) && !update) {
        /* Installed already, by this project or another: the cache holds one
         * tree of a package. One this project cannot use is an error, not a
         * silent build against it. */
        char inst_hash[160], inst_ver[128];
        if (!ae_fetch_record_get(record, "hash", inst_hash, sizeof(inst_hash))) {
            /* A release artifact, or a git clone from before #1362: no hash
             * to check or to pin. */
            return ae_add_record(package, version, listed, pinned, NULL);
        }
        if (ae_fetch_record_get(record, "version", inst_ver, sizeof(inst_ver)) &&
            !ae_same_version(inst_ver, want)) {
            fprintf(stderr,
                "Error: %s is installed at %s, not %s; the package cache holds one\n"
                "       version of a package. To replace it: ae add %s%s%s --update\n",
                package, inst_ver, want, package, version ? "@" : "", version ? version : "");
            return 1;
        }
        if (pinned[0] && strcmp(pinned, inst_hash) != 0) {
            fprintf(stderr,
                "Error: the installed %s is another tree than aether.toml pins:\n"
                "         pinned     %s\n"
                "         installed  %s\n"
                "       Remove %s and run `ae add %s` to fetch the pinned tree,\n"
                "       or take a new tree with `ae add %s --update`.\n",
                package, pinned, inst_hash, pkg_dir, package, package);
            return 1;
        }
        return ae_add_record(package, version, listed, pinned, inst_hash);
    }

    /* A fresh install goes straight to the cache path; an update goes beside
     * the installed tree and replaces it only once it is complete. */
    int replacing = dir_exists(pkg_dir);
    char dest[1100], dest_record[1120];
    snprintf(dest, sizeof(dest), replacing ? "%s.new" : "%s", pkg_dir);
    snprintf(dest_record, sizeof(dest_record), "%s.fetched", dest);
    if (replacing) ae_add_rmrf(dest);       /* an interrupted update's */
    remove(dest_record);
    {
        char parent[1024];
        snprintf(parent, sizeof(parent), "%s", pkg_dir);
        char* slash = strrchr(parent, '/');
        if (slash) { *slash = '\0'; mkdirs(parent); }
    }

    char hash[160] = "";
    int installed = 0;
    /* Prefer a published release artifact when one matches this host
     * (#1360): faster than building the source, needs no toolchain to
     * consume, and pinned against an immutable asset rather than a movable
     * tag (its .sha256 verifies it). A release is a tag's, so a commit has
     * none to look for, unless --target asked for one by name. */
    if (version && !force_source && (target || !ae_version_is_commit(version))) {
        int r = ae_try_release_asset(package, version, dest, target);
        if (r < 0) {                        /* checksum mismatch / target error, reported */
            ae_add_rmrf(dest);
            return 1;
        }
        installed = r > 0;
    }
    if (!installed) {
        char tool[1400];
        if (ae_fetch_tool(tool, sizeof(tool)) != 0) return 1;
        printf("Downloading...\n");
        fflush(stdout);
        if (ae_fetch_source(tool, package, version, dest, dest_record) != 0) {
            if (version) {
                fprintf(stderr, "Error: Version '%s' of %s could not be fetched:\n", version, package);
                ae_fetch_print_error(dest_record);
                ae_fetch_print_tags(tool, package, dest_record);
            } else {
                fprintf(stderr, "Failed to download package:\n");
                ae_fetch_print_error(dest_record);
                fprintf(stderr, "Check that the repository exists: https://%s\n", package);
            }
            remove(dest_record);
            ae_add_rmrf(dest);
            return 1;
        }
        char url[1600];
        ae_fetch_record_get(dest_record, "hash", hash, sizeof(hash));
        ae_fetch_record_get(dest_record, "url", url, sizeof(url));
        if (pinned[0] && !update && strcmp(pinned, hash) != 0) {
            fprintf(stderr,
                "Error: %s%s%s is not the tree aether.toml pins:\n"
                "         pinned   %s\n"
                "         fetched  %s\n"
                "       The archive changed since it was pinned (a moved tag, a new\n"
                "       default-branch commit). To take the new tree: ae add %s --update\n",
                package, version ? "@" : "", version ? version : "", pinned, hash, package);
            remove(dest_record);
            ae_add_rmrf(dest);
            return 1;
        }
        FILE* rf = fopen(dest_record, "a");
        if (!rf || fprintf(rf, "version %s\n", want) < 0 || fclose(rf) != 0) {
            fprintf(stderr, "Error: could not write %s\n", dest_record);
            remove(dest_record);
            ae_add_rmrf(dest);
            return 1;
        }
        printf("Fetched %s\n", url);
    }

    if (replacing) {
        ae_add_rmrf(pkg_dir);
        remove(record);
        if (rename(dest, pkg_dir) != 0) {
            fprintf(stderr, "Error: could not move %s to %s\n", dest, pkg_dir);
            return 1;
        }
        if (!installed && rename(dest_record, record) != 0) {
            fprintf(stderr, "Error: could not move %s to %s\n", dest_record, record);
            return 1;
        }
    } else if (installed) {
        remove(record);                     /* a removed source install's */
    }
    return ae_add_record(package, version, listed, pinned, installed ? NULL : hash);
}

/* What an example's header says about building it (#3105). The examples
 * say how each one runs (examples/README.md, "Writing an example"):
 * `// Run: ae run <this file> [-- args]` is a program `ae examples` builds;
 * `// Part of: <file>` is a module of another example; any other Run (`ae
 * help`, `sh script`, a project directory, `--lib`) is run that way, by
 * `make check-examples`. A file with no header at all, in a directory of
 * plain programs, is built as it always was. `how` gets the Run line. */
enum { AE_EXAMPLE_BUILD, AE_EXAMPLE_PART, AE_EXAMPLE_OTHER };

static void ae_slashes_forward(char* p) {
    for (; *p; p++) if (*p == '\\') *p = '/';
}

static int example_kind(const char* src, char* how, size_t how_size) {
    how[0] = '\0';
    FILE* f = fopen(src, "r");
    if (!f) return AE_EXAMPLE_BUILD;   /* the build says why it cannot read it */
    char line[1024];
    char run[1024] = "";
    int part = 0, in_header = 1, contrib = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0') continue;
        if (in_header && strncmp(line, "//", 2) != 0) in_header = 0;   /* the header ends */
        if (in_header) {
            if (strncmp(line, "// Part of:", 11) == 0) part = 1;
            if (strncmp(line, "// Run: ", 8) == 0 && !run[0]) snprintf(run, sizeof(run), "%s", line + 8);
        } else if (strncmp(line, "import contrib.", 15) == 0) {
            contrib = 1;
        }
    }
    fclose(f);
    if (part) return AE_EXAMPLE_PART;
    /* A contrib bridge's archive comes from `make contrib`, and the bridge's
     * own job builds the examples that import one. */
    if (contrib) {
        snprintf(how, how_size, "%s, with its contrib bridge built", run[0] ? run : "ae run");
        return AE_EXAMPLE_OTHER;
    }
    if (!run[0]) return AE_EXAMPLE_BUILD;
    snprintf(how, how_size, "%s", run);
    if (strncmp(run, "ae run ", 7) != 0) return AE_EXAMPLE_OTHER;
    /* The file run, and nothing after it but the program's own `--` args. */
    char target[1024];
    const char* t = run + 7;
    size_t len = strcspn(t, " ");
    if (len == 0 || len >= sizeof(target)) return AE_EXAMPLE_OTHER;
    memcpy(target, t, len);
    target[len] = '\0';
    const char* rest = t + len;
    while (*rest == ' ') rest++;
    if (*rest && strncmp(rest, "--", 2) != 0) return AE_EXAMPLE_OTHER;
    if (rest[0] == '-' && rest[1] == '-' && rest[2] != '\0' && rest[2] != ' ') return AE_EXAMPLE_OTHER;
    char me[2048];
    snprintf(me, sizeof(me), "%s", src);
    ae_slashes_forward(me);
    ae_slashes_forward(target);
    size_t ml = strlen(me), tl = strlen(target);
    int same = ml >= tl && strcmp(me + ml - tl, target) == 0 &&
               (ml == tl || me[ml - tl - 1] == '/');
    return same ? AE_EXAMPLE_BUILD : AE_EXAMPLE_OTHER;
}

/* The output name of an example: its path under the examples directory with
 * the slashes as underscores, so examples/01-language/01-hello.ae and two
 * main.ae files in different directories each get a name of their own (the
 * file's base name alone made them overwrite each other). */
static char* example_output_name(const char* src, const char* examples_dir) {
    char* p = ae_path_printf("%s", src);
    char* dir = ae_path_printf("%s", examples_dir);
    ae_slashes_forward(p);
    ae_slashes_forward(dir);
    size_t dl = strlen(dir);
    while (dl > 0 && dir[dl - 1] == '/') dir[--dl] = '\0';
    const char* rel = p;
    if (dl > 0 && strncmp(p, dir, dl) == 0 && p[dl] == '/') {
        rel = p + dl + 1;
    } else {
        /* An absolute listing (Windows `dir /s`): after the directory's own
         * name, the last time it appears. */
        const char* base = strrchr(dir, '/');
        base = base ? base + 1 : dir;
        char* marker = ae_path_printf("/%s/", base);
        const char* at = NULL;
        for (const char* q = strstr(p, marker); q; q = strstr(q + 1, marker)) at = q;
        if (at) rel = at + strlen(marker);
        free(marker);
    }
    char* name = ae_path_printf("%s", rel);
    for (char* q = name; *q; q++) if (*q == '/') *q = '_';
    char* dot = strrchr(name, '.');
    if (dot && strcmp(dot, ".ae") == 0) *dot = '\0';
    free(p);
    free(dir);
    return name;
}

static int cmd_examples(int argc, char** argv) {
    const char* examples_dir = "examples";
    if (argc > 0 && argv[0][0] != '-') {
        if (!is_safe_path(argv[0])) {
            fprintf(stderr, "Error: Invalid characters in path\n");
            return 1;
        }
        examples_dir = argv[0];
    }

    /* Every example, each path whole (#2862): the list grows, and every path
     * built from an example's below is a heap string. Read 511 bytes at a
     * time into 512 rows, a longer path came back as two files, neither of
     * which exists, and the 513th example on was refused. */
    char** files = NULL;
    int file_count = 0;
    int file_cap = 0;

#ifdef _WIN32
    char* find_cmd = ae_path_printf("dir /b /s \"%s\\*.ae\" 2>nul", examples_dir);
#else
    char* find_cmd = ae_path_printf("find \"%s\" -name '*.ae' -type f 2>/dev/null | sort", examples_dir);
#endif
    FILE* pipe = popen(find_cmd, "r");
    free(find_cmd);
    if (pipe) {
        char* line = NULL;
        size_t line_cap = 0;
        while (ae_read_line(pipe, &line, &line_cap) > 0) {
            line[strcspn(line, "\n\r")] = '\0';
            if (!line[0]) continue;
            files = ae_grow_array(files, file_count, &file_cap, sizeof(char*));
            files[file_count++] = ae_path_printf("%s", line);
        }
        free(line);
        pclose(pipe);
    }

    if (file_count == 0) {
        printf("No .ae files found in %s/\n", examples_dir);
        free(files);
        return 0;
    }

    printf("Building %d example(s)...\n\n", file_count);

    mkdirs("build/examples");

    int pass = 0, fail = 0, skipped = 0;

    for (int i = 0; i < file_count; i++) {
        const char* src = files[i];

        // Skip module files (lib/) and project mains (packages/) —
        // these need `ae run` with module orchestration, not bare aetherc.
        if (strstr(src, "/lib/") || strstr(src, "\\lib\\") ||
            strstr(src, "/packages/") || strstr(src, "\\packages\\")) {
            skipped++;
            continue;
        }

        /* #3105: what the example's header says. A module of another
         * example is not built alone; one run another way is said so and
         * left to `make check-examples`. */
        char how[1024];
        int kind = example_kind(src, how, sizeof(how));
        if (kind == AE_EXAMPLE_PART) {
            skipped++;
            continue;
        }
        char* base = example_output_name(src, examples_dir);
        if (kind == AE_EXAMPLE_OTHER) {
            printf("  %-30s SKIP (run as: %s)\n", base, how);
            free(base);
            skipped++;
            continue;
        }

        printf("  %-30s ", base);
        fflush(stdout);

        char cmd[AE_CMD_BUF];
        char* c_file = ae_path_printf("build/examples/%s.c", base);
        char* exe_file = ae_path_printf("build/examples/%s" EXE_EXT, base);
        free(base);

        // Find extra .c files in the same directory as the .ae source
        char* src_dir = ae_path_printf("%s", src);
        char* last_sep = strrchr(src_dir, '/');
        if (!last_sep) last_sep = strrchr(src_dir, '\\');
        if (last_sep) *last_sep = '\0';
        else { free(src_dir); src_dir = ae_path_printf("."); }

        char* extra_c = ae_path_printf("%s", "");
#ifdef _WIN32
        char* find_c = ae_path_printf("dir /b \"%s\\*.c\" 2>nul", src_dir);
#else
        char* find_c = ae_path_printf("find \"%s\" -maxdepth 1 -name '*.c' 2>/dev/null", src_dir);
#endif
        FILE* c_pipe = popen(find_c, "r");
        free(find_c);
        if (c_pipe) {
            char* c_line = NULL;
            size_t c_cap = 0;
            while (ae_read_line(c_pipe, &c_line, &c_cap) > 0) {
                c_line[strcspn(c_line, "\n\r")] = '\0';
                if (!c_line[0]) continue;
#ifdef _WIN32
                ae_path_appendf(&extra_c, " %s\\%s", src_dir, c_line);
#else
                ae_path_appendf(&extra_c, " %s", c_line);
#endif
            }
            free(c_line);
            pclose(c_pipe);
        }
        free(src_dir);

        // Step 1: compile .ae -> .c
        // GCC conservatively assumes src (char* from glob) may be PATH_MAX-sized;
        // cmd[8192] is sufficient for real-world paths.
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wformat-truncation"
#endif
        build_aetherc_cmd(cmd, sizeof(cmd), src, c_file);
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif
        if (run_cmd_quiet(cmd) != 0) {
            printf("FAIL (compile)\n");
            fail++;
        } else {
            // Step 2: link .c + extra -> exe
            const char* extra = extra_c[0] ? extra_c : NULL;
            build_gcc_cmd(cmd, sizeof(cmd), c_file, exe_file, true, extra);
            if (run_cmd_quiet(cmd) != 0) {
                printf("FAIL (build)\n");
                fail++;
            } else {
                printf("OK\n");
                pass++;
            }
            remove(c_file);
        }
        free(extra_c);
        free(c_file);
        free(exe_file);
    }

    printf("\n%d passed, %d failed, %d total\n", pass, fail, file_count - skipped);
    printf("Binaries in build/examples/\n");
    for (int i = 0; i < file_count; i++) free(files[i]);
    free(files);
    return (fail > 0) ? 1 : 0;
}

// REPL session: accumulated lines that persist across evaluations.
// Each entry is a statement (assignment, function def, etc.) that gets
// replayed before the current input so variables/functions stay in scope.

// --------------------------------------------------------------------------
// Cache management command
// --------------------------------------------------------------------------

static int cmd_cache(int argc, char** argv) {
    const char* sub = argc > 0 ? argv[0] : "info";

    /* The identity of the C compiler a build would use ($AE_CC, $CC, else
     * the default), as the cache key folds it. `make` records it beside
     * libaether.a, so a build by the archive's own compiler links the
     * archive without asking which C runtime it targets (archive_crt_check).
     * Before init_cache_dir: it reads and makes nothing there. */
    if (strcmp(sub, "ccid") == 0) {
        unsigned long long id = cache_c_compiler_id();
        if (!id) {
            fprintf(stderr, "ae cache ccid: the C compiler's identity is not known\n");
            return 1;
        }
        printf("%016llx\n", id);
        return 0;
    }

    /* The directory the builder actually writes to, AETHER_CACHE_DIR included.
     * Guessing "$HOME/.aether/cache" here made `ae cache` report and clear a
     * directory the build was not using whenever that variable was set. */
    init_cache_dir();
    const char* cache_path = s_cache_dir;

    if (strcmp(sub, "clear") == 0) {
#ifdef _WIN32
        char pattern[600];
        snprintf(pattern, sizeof(pattern), "%s\\*", cache_path);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) {
            printf("Cache is empty (no cache directory).\n");
            return 0;
        }
        int count = 0;
        do {
            if (fd.cFileName[0] == '.') continue;
            char full[1024];
            snprintf(full, sizeof(full), "%s\\%s", cache_path, fd.cFileName);
            remove(full);
            count++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
#else
        DIR* d = opendir(cache_path);
        if (!d) {
            printf("Cache is empty (no cache directory).\n");
            return 0;
        }
        int count = 0;
        struct dirent* entry;
        while ((entry = readdir(d)) != NULL) {
            if (entry->d_name[0] == '.') continue;
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", cache_path, entry->d_name);
            remove(full);
            count++;
        }
        closedir(d);
#endif
        printf("Cleared %d cached build(s) from %s\n", count, cache_path);
        return 0;
    }

    if (strcmp(sub, "gc") == 0) {
        /* Enforce the cap now, ignoring the ten-minute stamp. */
        int removed = cache_enforce_limit(NULL, 1);
        unsigned long long bytes = 0;
        int slots = 0;
        cache_usage(&bytes, &slots);
        printf("Evicted %d build(s); cache now %d build(s), %.1f MB (limit %llu MB)\n",
               removed, slots, (double)bytes / (1024.0 * 1024.0),
               cache_max_bytes() / (1024ULL * 1024ULL));
        return 0;
    }
    if (strcmp(sub, "info") != 0) {
        fprintf(stderr, "Usage: ae cache [info|gc|clear|ccid]\n");
        return 1;
    }

    // Default: show cache info. The count and size are the cached builds
    // (what the cap governs); depfiles and in-flight temps are not counted.
    unsigned long long bytes = 0;
    int slots = 0;
    cache_usage(&bytes, &slots);
    if (!dir_exists(cache_path)) {
        printf("Cache: empty\nLocation: %s\n", cache_path);
    } else {
        /* "0 build(s)" for a present-but-empty directory, as before: the
         * cache_dir_override driver reads the count back after a clear. */
        printf("Cache: %d build(s), %.1f MB\nLocation: %s\n",
               slots, (double)bytes / (1024.0 * 1024.0), cache_path);
    }
    unsigned long long max = cache_max_bytes();
    if (max == 0)
        printf("Limit: unlimited (AETHER_CACHE_MAX_MB=0)\n");
    else
        printf("Limit: %llu MB (AETHER_CACHE_MAX_MB), least-recently-used builds are evicted past it\n",
               max / (1024ULL * 1024ULL));
    printf("Use 'ae cache gc' to enforce the limit now, 'ae cache clear' to empty it.\n");
    return 0;
}

// --------------------------------------------------------------------------
// `ae cflags` — pkg-config-style include + link flags for external tools.
// Issue #329 follow-on item 1. External tooling can `$(ae cflags)` instead
// of carrying its own copy of the include-path / lib-path layout (which
// the install always knows better than any caller does).
// --------------------------------------------------------------------------

static void cflags_usage(void) {
    printf("Usage: ae cflags [--cflags|--libs] [--cc <compiler>]\n");
    printf("  Print the include and link flags so external builds can:\n");
    printf("      gcc your.c $(ae cflags) -o your\n");
    printf("  Without arguments, prints both. Pass --cflags or --libs to subset.\n");
    printf("  The flags one compiler needs and another refuses (Clang's bracket\n");
    printf("  depth, GCC's relation limit) are those of the compiler ae drives:\n");
    printf("  $AE_CC, then $CC, else gcc, else cc. --cc names the compiler, as a\n");
    printf("  command, that the build will use instead, and it is asked:\n");
    printf("      clang your.c $(ae cflags --cc clang) -o your\n");
}

static int cmd_cflags(int argc, char** argv) {
    bool want_cflags = true;
    bool want_libs   = true;
    /* The compiler the compiler-specific flags are asked of (--cc): the
     * one `ae` drives unless the caller names the one its build uses. A
     * build that drives Clang by its own means (a Makefile's CC) got GCC's
     * relation limit from `ae cflags`, asked of the gcc on PATH (#3848). */
    const char* cc = NULL;

    // Optional refinement: callers that only need one half (compile- or
    // link-side) can pass --cflags / --libs to subset the output. With
    // no arguments, both are emitted on one line — pkg-config behaviour.
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--cflags") == 0) {
            want_libs = false;
        } else if (strcmp(argv[i], "--libs") == 0) {
            want_cflags = false;
        } else if (strcmp(argv[i], "--cc") == 0 || strncmp(argv[i], "--cc=", 5) == 0) {
            cc = argv[i][4] == '=' ? argv[i] + 5 : (i + 1 < argc ? argv[++i] : NULL);
            if (!cc || !*cc) {
                fprintf(stderr, "ae cflags: --cc needs a compiler command\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            cflags_usage();
            return 0;
        } else {
            fprintf(stderr, "ae cflags: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    int wrote_anything = 0;

    if (want_cflags) {
        /* Semantics before paths. -fwrapv is what makes the generated C
         * implement Aether's wrapping `int` (#1957); a build system that
         * compiles `aetherc` output without it gets a different program from
         * -O2 upward, which is how ae3d's black_hole example came to draw a
         * black window on Windows. Emitted unconditionally, so the documented
         * `gcc your.c $(ae cflags)` recipe is right even on an install whose
         * include list came back empty.
         *
         * &[1] skips the macro's leading space: it is written to be appended
         * to an existing flag string, and here it starts the line. Indexed
         * rather than `+ 1`, which clang reads as the string-plus-integer
         * mistake and warns about (-Wstring-plus-int); the intent is the same
         * and this spelling states it. */
        fputs(&AETHER_WRAP_CFLAGS[1], stdout);
        /* The defines the archive was built with, for a build that compiles
         * runtime or std sources beside it (AETHER_REQUIRED_DEFINES). */
        fputs(" " AETHER_REQUIRED_DEFINES, stdout);
        wrote_anything = 1;
        if (tc_include_flags()[0]) {
            fputc(' ', stdout);
            fputs(tc_include_flags(), stdout);
        }
        /* The compiler the flags below are for: --cc's, else the one `ae`
         * would drive. On Windows a gcc already installed: a flags query
         * never downloads one. */
        if (!cc) {
#if defined(_WIN32)
            cc = find_gcc_windows(false) ? s_gcc_cmd : NULL;
#else
            cc = posix_driven_cc();
#endif
        }
#if defined(_WIN32)
        /* #3023: the assembler flag every `ae` build on Windows passes
         * (win_avx_stack_flags), for a build that compiles aetherc output
         * itself: a @target("avx2") region is AVX code whatever its flags. */
        if (cc) fputs(win_avx_stack_flags(cc, get_cflags()), stdout);
#endif
        /* #3574: the bracket depth every `ae` build gives a Clang
         * (bracket_depth_flags), for a build that compiles aetherc output
         * itself: Clang refuses the C of blocks nested past 256 brackets
         * otherwise. */
        fputs(bracket_depth_flags(cc), stdout);
        /* #3848: GCC's float relations off, as on every `ae` compile, for C
         * built by hand from generated C (aeb, --emit=csrc): without it a
         * float comparison beside a NaN can answer wrong from -O1 up. When
         * the compiler is a GCC that takes it. */
        fputs(gcc_relation_flags(cc), stdout);
    }

    if (want_libs) {
        // Library: always link against -laether plus the platform's
        // pthread / math libs that every Aether program needs. The
        // explicit `-L<dir>` keeps `-laether` resolvable even when the
        // install path isn't on the linker's default search list.
        /* #4013: the archive `ae build` links with this compiler, where the
         * toolchain carries one for another C runtime (the Windows
         * release's lib/ucrt/, with the OpenSSL and zlib its link names).
         * Where none matches, the first, as before: a link outside `ae` has
         * no runtime compiled from source to fall back on. */
        if (tc.has_lib && tc.lib[0] && archive_has_variants()) {
            const char* lcc = cc;
            if (!lcc) {
#if defined(_WIN32)
                lcc = find_gcc_windows(false) ? s_gcc_cmd : NULL;
#else
                lcc = posix_driven_cc();
#endif
            }
            if (lcc) {
                archive_crt_check(lcc);
                if (!tc.has_lib) {
                    tc.has_lib = true;
                    g_crt_refused = 0;
                }
            }
        }
        if (tc.has_lib && tc.lib[0]) {
            char libdir[1024];
            strncpy(libdir, tc.lib, sizeof(libdir) - 1);
            libdir[sizeof(libdir) - 1] = '\0';
            // Strip /libaether.a from the end → libdir.
            char* slash = strrchr(libdir, '/');
            if (!slash) slash = strrchr(libdir, '\\');
            if (slash) *slash = '\0';
            if (wrote_anything) fputc(' ', stdout);
            printf("-L%s", libdir);
            /* The contrib archives `make contrib` and a release install put
             * beside libaether (libaether_sqlite.a, libsqlite3.a and kin), as
             * `ae build`'s own link line gives them: a build of aetherc
             * output that links a contrib module's @link libraries
             * (-laether_sqlite) found nothing without it. Only when the
             * directory exists, for the reason `ae build` gives: macOS ld
             * warns on a missing -L. */
            {
                char contrib[1100];
                snprintf(contrib, sizeof(contrib), "%s/contrib", libdir);
                if (dir_exists(contrib)) printf(" -L%s", contrib);
            }
#if defined(_WIN32)
            /* The C entry point of an --emit=obj object on Windows, where a
             * COFF weak main() is not reliably kept from libmingw32's WinMain
             * one (runtime/windows/aether_lib_main.c): an archive member,
             * linked only for a program with no main() of its own. Named
             * first, ahead of -laether and the compiler's -lmingw32. */
            {
                char entry[1100];
                snprintf(entry, sizeof(entry), "%s/libaether_main.a", libdir);
                if (path_exists(entry)) fputs(" -laether_main", stdout);
            }
#endif
            fputs(" -laether", stdout);
            wrote_anything = 1;
        }
        if (wrote_anything) fputc(' ', stdout);
        fputs("-pthread -lm", stdout);
        wrote_anything = 1;
#ifdef __APPLE__
        /* The same default `ae build` applies (default_macos_deployment_target),
         * for the caller's own compiler, which `ae` cannot set an environment
         * for: without it ld warns when a Homebrew dylib named below was built
         * for a newer macOS than the SDK's. Omitted when the caller set
         * MACOSX_DEPLOYMENT_TARGET, which the compiler reads itself. */
        if (!getenv("MACOSX_DEPLOYMENT_TARGET")) {
            char target[32];
            if (running_macos_target(target, sizeof(target)))
                printf(" -mmacosx-version-min=%s", target);
        }
#endif

        /* Windows system libraries. libaether references Winsock, the Crypto
         * API and dbghelp's symboliser regardless of which std modules the
         * consumer imports, so these are unconditional -- exactly as they are
         * on `ae build`'s own link line, which uses this same macro. Omitting
         * them made the documented `gcc your.c $(ae cflags)` recipe fail to
         * link on Windows. */
#if defined(_WIN32)
        fputc(' ', stdout);
        fputs(AETHER_WIN_SYSTEM_LIBS, stdout);
#endif

        // Transitive deps. libaether.a was compiled with whatever optional
        // libraries pkg-config detected at Aether-build time (PCRE2 for
        // std.regex; OpenSSL for std.cryptography and std.http TLS; zlib
        // for std.zlib and HTTP gzip; nghttp2 for h2). Downstream binaries
        // that use those modules need the SAME libs on their link line, or
        // they get `undefined reference to pcre2_*` and similar at link
        // time. `ae build` (cmd_build, ae.c:~1877) already appends these
        // strings; `ae cflags` did not — the docs promise "use $(ae cflags)
        // in your gcc line" but that promise was broken for any binary
        // touching the four optional modules above. Now matched.
        //
        // Empty-string guard: pkg-config-failed builds set the macro to
        // ""; we skip the empty case so downstream doesn't see stray
        // whitespace.
#ifdef AETHER_OPENSSL_LIBS
        if (AETHER_OPENSSL_LIBS[0]) { fputc(' ', stdout); fputs(AETHER_OPENSSL_LIBS, stdout); }
#endif
#ifdef AETHER_ZLIB_LIBS
        if (AETHER_ZLIB_LIBS[0])    { fputc(' ', stdout); fputs(AETHER_ZLIB_LIBS, stdout); }
#endif
#ifdef AETHER_NGHTTP2_LIBS
        if (AETHER_NGHTTP2_LIBS[0]) { fputc(' ', stdout); fputs(AETHER_NGHTTP2_LIBS, stdout); }
#endif
#ifdef AETHER_PCRE2_LIBS
        if (AETHER_PCRE2_LIBS[0])   { fputc(' ', stdout); fputs(AETHER_PCRE2_LIBS, stdout); }
#endif
#ifdef AETHER_YAML_LIBS
        if (AETHER_YAML_LIBS[0])    { fputc(' ', stdout); fputs(AETHER_YAML_LIBS, stdout); }
#endif
    }

    if (wrote_anything) fputc('\n', stdout);
    return 0;
}

// --------------------------------------------------------------------------
// Help and main
// --------------------------------------------------------------------------

static void print_usage(void) {
    printf("Aether %s - Actor-based systems programming language\n\n", AE_VERSION);
    printf("Usage:\n");
    printf("  ae <command> [arguments]\n\n");
    printf("Commands:\n");
    printf("  init <name>          Create a new Aether project\n");
    printf("  run [file.ae]        Compile and run a program\n");
    printf("  build [file.ae]      Compile to executable\n");
    printf("  build --target wasm  Compile to WebAssembly (.js + .wasm)\n");
    printf("  check [file.ae]      Report every error without building\n");
    printf("  fmt [--check] [path] Format source (stdin->stdout, or files/dirs in place)\n");
    printf("  bindgen consts <h>   Import C macro constants from a header as Aether consts\n");
    printf("  inspect [file.ae]    Show what a script declares (imports, capabilities, exports, decls)\n");
    printf("  pad [path]...        Report struct, message and actor layout and padding (--fix, --verify)\n");
    printf("  test [file|dir]...   Discover and run tests (--list, --format=tap|aeocha-v1)\n");
    printf("  add <package>        Add a dependency\n");
    printf("  cache [gc|clear]     Show, trim to its limit, or clear the build cache\n");
    printf("  cflags               Print -I/-L/-laether for embedding in external builds\n");
    printf("  checksec <binary>    Report the hardening a built artifact carries\n");
    printf("  lib-path             Print the resolved module-search chain\n");
    printf("  lib-info <library>   Print the symbol catalog of an --emit=lib library\n");
    printf("  examples [dir]       Build the example programs into build/examples/\n");
    printf("  toolchain zig        Install the pinned Zig for --target builds (--check verifies)\n");
    printf("  repl                 Start interactive REPL\n");
    printf("  install [<v>]        Install a release (latest if omitted)\n");
    printf("  upgrade              Install the latest release and switch to it\n");
    printf("  use <v>              Switch to an installed version\n");
    printf("  version              Show version / list installed versions\n");
    printf("  version list         List all available releases\n");
    printf("  help                 Show this help\n");
    printf("\n  ae <command> --help (or -h) shows a command's own options.\n");
    printf("\nExamples:\n");
    printf("  ae init myproject          Create a new project\n");
    printf("  ae run hello.ae            Run a single file\n");
    printf("  ae run                     Run project (uses aether.toml)\n");
    printf("  ae build app.ae -o myapp   Build an executable\n");
    printf("  ae test                    Run all tests in tests/\n");
    printf("  ae test --format=tap       Emit an aggregated TAP v13 stream\n");
    printf("  ae add github.com/u/pkg    Add a dependency\n");
    printf("\nOptions:\n");
    printf("  -v, --verbose        Show detailed output\n");
    printf("  -D NAME              Declare a build symbol for `when defined(NAME)` (run, build,\n");
    printf("                       check, test; adds to the manifest's [build] defines)\n");
    printf("  --lib <dir>[%c<dir>...]  Add to the module search path, after the project's\n",
           AETHER_LIB_PATH_SEP_CHAR);
    printf("                       lib/ (PATH-style, left-to-right; repeated flag also\n");
    printf("                       accepted: --lib a --lib b)\n");
    printf("\nEnvironment:\n");
    printf("  AETHER_HOME          Aether installation directory\n");
    printf("  AETHER_LIB_DIR       Same shape as --lib; PATH-style list of module search dirs,\n");
    printf("                       searched after lib/ when no --lib is given\n");
    printf("  AETHER_NO_AEA=1      Parse installed std modules from source, ignoring their\n");
    printf("                       compiled artifacts in lib/aether/modules/\n");
    printf("  AETHER_AEA_TRACE=1   Say on stderr which modules came from a compiled artifact\n");
}

// `ae lib-info <path>` — dump the symbol catalog embedded in a
// `--emit=lib` artifact (issue #403). Opens the .so/.dylib/.dll via
// dlopen, dlsym for the canonical `aether_lib_meta` entry point,
// walks the returned struct, and prints in human-readable form.
//
// The schema is layout-compatible with runtime/aether_lib_meta.h's
// AetherLibMeta — the `_AeLibInfo*` mirror structs are declared near
// the top of this file (shared with the binary-import prepass).
// Updates to the schema must touch BOTH that declaration and the
// canonical header in lock-step.

/* `ae lib-path` — introspect the resolved module-search chain.
 *
 * Prints the directories `ae run` / `ae build` would search for
 * `import foo` resolution, one per line, in order. Same shape as
 * `python -c "import sys; print(*sys.path,sep='\n')"`. Resolves
 * from the same inputs the real build path uses — repeated
 * `--lib` flags, separator-string `--lib a:b`, AETHER_LIB_DIR env
 * var — so the output answers "what would the toolchain see right
 * now?" without having to read the user's shell config.
 *
 * Usage:
 *     ae lib-path                      # default chain (just `lib`)
 *     ae lib-path --lib a --lib b      # show what these flags resolve to
 *     AETHER_LIB_DIR=a:b ae lib-path   # show what the env var resolves to
 *
 * Issue #413. */
static void lib_path_usage(void) {
    printf("Usage: ae lib-path [--lib <dir>%c<dir>...]...\n",
           AETHER_LIB_PATH_SEP_CHAR);
    printf("  Print the resolved module-search chain in order.\n");
    printf("  Useful for debugging \"why isn't my import resolving?\"\n");
    printf("  The project's `lib` comes first; --lib flags on this command line,\n");
    printf("  or AETHER_LIB_DIR when there are none, and the resolved dependencies\n");
    printf("  come after it, in that order (#3504).\n");
}

static int cmd_lib_path(int argc, char** argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
            tc_lib_dir_append(argv[++i]);
        } else if (strcmp(argv[i], "--override") == 0 && i + 1 < argc) {
            /* Accepted here too, so `ae lib-path --override ...` shows the
             * same chain the equivalent `ae run` would use. */
            ae_dep_override_append(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            lib_path_usage();
            return 0;
        } else {
            fprintf(stderr, "ae lib-path: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }
    /* CLI --lib flags win over the env var, which seeds the chain only
     * when no flag set it; the project's `lib` comes first either way
     * (#3504). Walk the resolved chain directly so the output matches what
     * the real toolchain would see byte-for-byte (same normalisation, same
     * dedup, same trailing-slash rule). */
    tc_lib_dirs_seed_from_env();
    /* Force LF-only output. On Windows, the C runtime opens stdout
     * in text mode by default, converting every `\n` to `\r\n`.
     * That breaks string-equality comparisons in shell tests
     * (LF vs CRLF) AND breaks Unix tools that consume the output.
     * Writing the bytes directly via `fwrite` to stdout in text mode
     * still triggers the conversion; the right call is
     * `_setmode(_fileno(stdout), _O_BINARY)` so subsequent writes
     * pass through unchanged. On POSIX the call is a no-op. */
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    /* #1901: resolved dependencies join the chain too, so
     * `ae run x.ae --lib "$(ae lib-path)"` works and the package-cache layout
     * lives here rather than in every consumer's hand-written shell script.
     *
     * Walk up to the manifest first, exactly as `ae build` does. Without it
     * `ae lib-path` reports the dependencies only when run from the project
     * root and prints a bare `lib` from any subdirectory -- while `ae build`
     * from that same subdirectory resolves them fine. That inconsistency is
     * worst for the shell-script fallback above, which would silently hand
     * `--lib` an empty chain. */
    find_and_chdir_to_aether_toml(NULL);
    if (ae_resolve_dependencies() < 0) return 1;
    const char* chain[AETHER_LIB_DIRS_MAX + 1];
    int nc = tc_lib_chain(chain);
    for (int i = 0; i < nc; i++) {
        fputs(chain[i], stdout);
        fputc('\n', stdout);
    }
    return 0;
}

static int cmd_lib_info(int argc, char** argv) {
    if (argc < 1) {
        lib_info_usage(stderr);
        return 1;
    }
    const char* path = argv[0];

    /* Mapped only to read the catalog (ae_lib_open): RTLD_LAZY|RTLD_LOCAL
     * on POSIX, so a missing runtime dependency still lets lib-info dump
     * what is there; on Windows without running the DLL's init code or
     * loading its imports (#2297). One that does not load, built for another
     * machine, is read from its file. */
    AeCatalog cat;
    const _AeLibInfoMeta* m = NULL;
    void* h = ae_lib_open(path);
    if (h) {
        ae_meta_fn_t meta_fn = (ae_meta_fn_t)ae_lib_sym(h, "aether_lib_meta");
        m = meta_fn ? meta_fn() : NULL;
        memset(&cat, 0, sizeof(cat));
        cat.lib = h;
        if (!m) {
            fprintf(stderr,
                "ae lib-info: artifact has no `aether_lib_meta` export.\n"
                "Was it built with `--emit=lib`?\n");
            ae_catalog_close(&cat);
            return 1;
        }
    } else {
#ifdef _WIN32
        unsigned long why = (unsigned long)GetLastError();
#else
        const char* err = dlerror();
        char* why = ae_path_printf("%s", err ? err : "(no reason given)");
#endif
        m = ae_catalog_read(path, &cat);
#ifdef _WIN32
        if (!m) fprintf(stderr, "ae lib-info: cannot load %s (Windows error %lu)\n", path, why);
#else
        if (!m) fprintf(stderr, "ae lib-info: dlopen failed: %s\n", why);
        free(why);
#endif
        if (!m) return 1;
    }

    printf("Aether Library: %s\n", path);
    printf("  Schema:        %s\n",
           m->schema_version ? m->schema_version : "(none)");
    printf("  Aether:        %s\n",
           m->aether_version ? m->aether_version : "(unknown)");
    printf("  Source:        %s\n",
           (m->primary_source && m->primary_source[0])
             ? m->primary_source : "(unknown)");
    printf("  Functions:     %d\n", m->function_count);
    printf("  Closures:      %d\n", m->closure_count);
    /* constant_count lives past the "1.1" layout; guard on schema so a
     * pre-1.2 artifact (whose struct stops before this field) is never
     * misread. The codegen always writes "1.<minor>" with minor>=2 when
     * constants are present. */
    int has_consts_field = (m->schema_version &&
                            strcmp(m->schema_version, "1.0") != 0 &&
                            strcmp(m->schema_version, "1.1") != 0);
    if (has_consts_field) {
        printf("  Constants:     %d\n", m->constant_count);
    }
    int minor = ae_lib_meta_minor(m);
    if (minor >= 3) {
        printf("  Structs:       %d\n", m->struct_count);
    }
    if (minor >= 5) {
        printf("  Runtime:       %s\n", (m->runtime && m->runtime[0]) ? m->runtime : "static");
    if (minor >= 9 && m->string_release && m->string_release[0])
        printf("  String release: %s\n", m->string_release);
    }
    if (minor >= 7) {
        printf("  Actors:        %s\n", m->actors ? "yes" : "no");
    }
    if (minor >= 10 && m->outcome && m->outcome[0]) {
        printf("  Outcome:       %s\n", m->outcome);
    }
    /* #2957: none recorded is host ABI level 0 (Aether 0.856 and before). */
    printf("  Host ABI:      %d\n", minor >= 11 ? m->host_abi : 0);
    printf("  Runtime ABI:   %s\n", minor >= 11 && m->runtime_abi ? m->runtime_abi : "(not recorded)");
    if (minor >= 11) printf("  Requires:      %s\n", m->requires && m->requires[0] ? m->requires : "(nothing)");
    fflush(stdout);
    printf("  Importable:    %s\n", ae_lib_check_compat(m, path) == 0 ? "yes, by this ae" : "no (above)");
    printf("\n");

    if (m->function_count > 0 && m->functions) {
        for (int i = 0; i < m->function_count; i++) {
            const _AeLibInfoFn* f = &m->functions[i];
            const char* aname = f->aether_name ? f->aether_name : "?";
            const char* csym  = f->c_symbol    ? f->c_symbol    : "?";
            const char* sig   = f->signature   ? f->signature   : "(?) -> ?";
            const char* src   = (f->source_file && f->source_file[0])
                                ? f->source_file : "<unknown>";
            /* Format: name + signature + (c_symbol if different) + source.
             * The source signature (schema >= 1.3) names typed pointers and
             * structs the display one flattens; it gets a line of its own. */
            const char* ssig = (minor >= 3 && m->source_signatures &&
                                m->source_signatures[i] && m->source_signatures[i][0])
                               ? m->source_signatures[i] : NULL;
            printf("  - %s%s\n", aname, sig);
            if (ssig) {
                printf("        as: %s%s\n", aname, ssig);
            }
            /* The package module it belongs to (schema >= 1.4, #2297). */
            if (minor >= 4 && m->function_modules && m->function_modules[i] &&
                m->function_modules[i][0]) {
                printf("        module: %s\n", m->function_modules[i]);
            }
            if (strcmp(aname, csym) != 0) {
                printf("        c_symbol: %s\n", csym);
            }
            printf("        @ %s:%d\n", src, f->source_line);
        }
    }

    /* v2 closure-context records (schema >= 1.1). These describe the
     * closure surface the flattened C ABI drops — builder/trailing-block
     * DSL entry points, closure-typed params, and capturing closure
     * literals — so a downstream Aether consumer can reconstruct the
     * builder-DSL with full fidelity. Guarded on the typed pointer being
     * present so a "1.0" function-only artifact prints nothing extra. */
    if (m->closure_count > 0 && m->closures) {
        printf("\n  Closure surface:\n");
        for (int i = 0; i < m->closure_count; i++) {
            const _AeLibInfoClosure* c = &m->closures[i];
            const char* role = c->role ? c->role : "?";
            const char* encl = c->enclosing_export ? c->enclosing_export : "?";
            const char* sig  = c->signature ? c->signature : "";
            const char* nm   = c->name ? c->name : "";
            const char* src  = (c->source_file && c->source_file[0])
                               ? c->source_file : "<unknown>";
            if (nm[0] && strcmp(nm, encl) != 0) {
                printf("  - [%s] %s.%s %s\n", role, encl, nm, sig);
            } else {
                printf("  - [%s] %s %s\n", role, encl, sig);
            }
            if (minor >= 6 && m->closure_modules && m->closure_modules[i] &&
                m->closure_modules[i][0]) {
                printf("        module: %s\n", m->closure_modules[i]);
            }
            if (minor >= 8 && m->closure_config_unused && m->closure_config_unused[i])
                printf("        config: never used\n");
            if (minor >= 13 && m->closure_factories && m->closure_factories[i] &&
                m->closure_factories[i][0])
                printf("        factory: %s\n", m->closure_factories[i]);
            for (int k = 0; k < c->capture_count && c->captures; k++) {
                const _AeLibInfoCap* cap = &c->captures[k];
                printf("        captures %s: %s\n",
                       cap->name ? cap->name : "?",
                       cap->type ? cap->type : "?");
            }
            printf("        @ %s:%d\n", src, c->source_line);
        }
    }

    /* v3 constant records (schema >= 1.2). Self-describing dump of the
     * exported scalar/string consts that now cross the .so boundary. Guarded
     * on the schema check above so a pre-1.2 artifact prints nothing extra. */
    if (has_consts_field && m->constant_count > 0 && m->constants) {
        printf("\n  Constants:\n");
        for (int i = 0; i < m->constant_count; i++) {
            const _AeLibInfoConst* k = &m->constants[i];
            printf("  - %s: %s = %s\n",
                   k->name  ? k->name  : "?",
                   k->type  ? k->type  : "?",
                   k->value ? k->value : "?");
            if (minor >= 4 && m->constant_modules && m->constant_modules[i] &&
                m->constant_modules[i][0]) {
                printf("        module: %s\n", m->constant_modules[i]);
            }
        }
    }

    /* v4 struct records (schema >= 1.3, #2297): the struct layouts an
     * importer re-declares, field by field. */
    if (minor >= 3 && m->struct_count > 0 && m->structs) {
        printf("\n  Structs:\n");
        for (int i = 0; i < m->struct_count; i++) {
            const _AeLibInfoStruct* st = &m->structs[i];
            const char* kind = (st->kind && st->kind[0]) ? st->kind : "";
            printf("  - %s%s%s\n", st->name ? st->name : "?",
                   kind[0] ? "  " : "", kind);
            for (int k = 0; k < st->field_count && st->fields; k++) {
                const _AeLibInfoField* fd = &st->fields[k];
                printf("        %s%s: %s\n",
                       (fd->flags && strcmp(fd->flags, "using") == 0) ? "using " : "",
                       fd->name ? fd->name : "?", fd->type ? fd->type : "?");
            }
            printf("        @ %s:%d\n",
                   (st->source_file && st->source_file[0]) ? st->source_file : "<unknown>",
                   st->source_line);
        }
    }

    /* Distinct type records (schema >= 1.14, #4101). */
    if (minor >= 14 && m->distinct_count > 0 && m->distinct_names && m->distinct_bases) {
        printf("\n  Distinct types:\n");
        for (int i = 0; i < m->distinct_count; i++) {
            const char* dm = m->distinct_modules ? m->distinct_modules[i] : NULL;
            printf("  - type %s = distinct %s%s%s\n",
                   m->distinct_names[i] ? m->distinct_names[i] : "?",
                   m->distinct_bases[i] ? m->distinct_bases[i] : "?",
                   (dm && dm[0]) ? "  module: " : "", (dm && dm[0]) ? dm : "");
        }
    }

    /* Enum records (schema >= 1.18, #4260). */
    if (minor >= 18 && m->enum_count > 0) {
        printf("\n  Enums:\n");
        for (int i = 0; i < m->enum_count; i++)
            printf("  - enum %s { %s }%s%s\n", m->enum_source_names[i], m->enum_members[i],
                   m->enum_modules[i][0] ? "  module: " : "", m->enum_modules[i]);
    }

    /* Modules whose state it compiled in (schema >= 1.15, #4097). */
    if (minor >= 15 && m->embedded_count > 0 && m->embedded_modules) {
        printf("\n  Compiled-in modules with state (a program that compiles one too has its own copy):\n");
        for (int i = 0; i < m->embedded_count; i++)
            printf("  - %s\n", m->embedded_modules[i] ? m->embedded_modules[i] : "?");
    }

    ae_catalog_close(&cat);
    return 0;
}

// ------------------------------------------------------------- ae fmt -------
// Read an entire file into a malloc'd NUL-terminated buffer (NULL on error).
static char* fmt_read_all(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

// Write `content` to `path` atomically via a temp file + rename.
static int fmt_write_all(const char* path, const char* content) {
    size_t plen = strlen(path);
    char* tmp = (char*)malloc(plen + 16);
    if (!tmp) return -1;
    snprintf(tmp, plen + 16, "%s.aefmt.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) { free(tmp); return -1; }
    size_t clen = strlen(content);
    int ok = (fwrite(content, 1, clen, f) == clen);
    if (fclose(f) != 0) ok = 0;
    if (!ok) { remove(tmp); free(tmp); return -1; }
    remove(path);   // Windows rename won't replace an existing file; no-op risk on POSIX is fine
    if (rename(tmp, path) != 0) { remove(tmp); free(tmp); return -1; }
    free(tmp);
    return 0;
}

/* ---- #2976: `ae fmt --short-names` ---------------------------------------
 *
 * A call that names its module twice, `json.json_free(v)`, is written
 * `json.free(v)` where the compiler resolves the two to the same
 * declaration. Only the compiler knows that (a long name whose short twin is
 * another function, as std.mem's raw externs beside its wrappers, must stay),
 * so `aetherc --emit=short-names` lists the calls, as `LINE:COLUMN:long:short`
 * at each call's callee, and this rewrites the name after the `.` there. A
 * file the compiler rejects keeps its names. */
static int g_fmt_short_names = 0;

typedef struct { int line; int col; char long_name[256]; char short_name[256]; } FmtRename;

/* The renames aetherc reports for `path` into a heap array; returns how
 * many, or -1 when the file does not check. */
static int fmt_short_name_renames(const char* path, FmtRename** out) {
    *out = NULL;
    char* lib_flags = tc_lib_flags();
    char* cmd = ae_strdup_printf("\"%s\"%s%s --emit=short-names \"%s\"", tc.compiler,
                                 defines_flags(), lib_flags, path);
    free(lib_flags);
    if (!cmd) return -1;
    char capture[1024];
    compile_log_path(capture, sizeof(capture));
    int rc = run_cmd_capture_stdout(cmd, capture);
    free(cmd);
    FILE* f = fopen(capture, "r");
    if (rc != 0 || !f) {
        if (f) fclose(f);
        remove(capture);
        return -1;
    }
    int n = 0, cap = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        FmtRename r;
        char longn[256], shortn[256];
        if (sscanf(line, "%d:%d:%255[^:]:%255[^:\r\n]", &r.line, &r.col, longn, shortn) != 4)
            continue;
        snprintf(r.long_name, sizeof(r.long_name), "%s", longn);
        snprintf(r.short_name, sizeof(r.short_name), "%s", shortn);
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            FmtRename* grown = (FmtRename*)realloc(*out, sizeof(FmtRename) * (size_t)cap);
            if (!grown) break;
            *out = grown;
        }
        (*out)[n++] = r;
    }
    fclose(f);
    remove(capture);
    return n;
}

static int fmt_is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* Applies the renames to `src`: at each call's position, the `.long` that
 * follows on its line, before the call's `(`, becomes `.short`. Returns a
 * new heap string; *applied counts the renames made. */
static char* fmt_apply_renames(const char* src, const FmtRename* r, int n, int* applied) {
    *applied = 0;
    size_t len = strlen(src);
    char* out = (char*)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, src, len + 1);
    /* Offsets of the edits, made from the last one back so earlier offsets
     * hold. */
    size_t* at = (size_t*)malloc(sizeof(size_t) * (size_t)(n > 0 ? n : 1));
    int* which = (int*)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
    if (!at || !which) { free(at); free(which); free(out); return NULL; }
    int m = 0;
    for (int k = 0; k < n; k++) {
        /* The start of line r[k].line. */
        size_t p = 0;
        int line = 1;
        while (line < r[k].line && p < len) { if (src[p] == '\n') line++; p++; }
        if (line != r[k].line) continue;
        size_t q = p + (size_t)(r[k].col > 0 ? r[k].col - 1 : 0);
        size_t ll = strlen(r[k].long_name);
        for (; q < len && src[q] != '\n'; q++) {
            if (src[q] != '.' || strncmp(src + q + 1, r[k].long_name, ll) != 0) continue;
            if (q == 0 || !fmt_is_ident_char(src[q - 1])) continue;
            size_t e = q + 1 + ll;
            if (e < len && fmt_is_ident_char(src[e])) continue;
            while (e < len && (src[e] == ' ' || src[e] == '\t')) e++;
            if (e >= len || src[e] != '(') continue;
            int dup = 0;
            for (int j = 0; j < m; j++) if (at[j] == q + 1) dup = 1;
            if (!dup) { at[m] = q + 1; which[m] = k; m++; }
            break;
        }
    }
    /* Last offset first. */
    for (int i = 1; i < m; i++) {
        size_t a = at[i]; int w = which[i]; int j = i - 1;
        while (j >= 0 && at[j] < a) { at[j + 1] = at[j]; which[j + 1] = which[j]; j--; }
        at[j + 1] = a; which[j + 1] = w;
    }
    for (int i = 0; i < m; i++) {
        const FmtRename* e = &r[which[i]];
        size_t ll = strlen(e->long_name), sl = strlen(e->short_name);
        size_t cur = strlen(out);
        memmove(out + at[i] + sl, out + at[i] + ll, cur - at[i] - ll + 1);
        memcpy(out + at[i], e->short_name, sl);
        (*applied)++;
    }
    free(at); free(which);
    return out;
}

// Format one file. check_mode: detect only, don't write. Returns 1 if changed
// (or would change), 0 if already formatted, -1 on error.
static int fmt_one_file(const char* path, int check_mode) {
    char* src = fmt_read_all(path);
    if (!src) { fprintf(stderr, "ae fmt: cannot read %s\n", path); return -1; }
    if (g_fmt_short_names) {
        /* Only the names change; the layout is the file's own, so a file
         * that was canonical stays so and one that was not changes in no
         * other place. */
        FmtRename* renames = NULL;
        int n = fmt_short_name_renames(path, &renames);
        int rc = 0;
        if (n < 0) {
            fprintf(stderr, "ae fmt: %s does not compile; its names are left as written\n", path);
        } else if (n > 0) {
            int applied = 0;
            char* renamed = fmt_apply_renames(src, renames, n, &applied);
            if (!renamed) {
                fprintf(stderr, "ae fmt: out of memory\n");
                rc = -1;
            } else {
                if (applied < n)
                    fprintf(stderr, "ae fmt: %s: %d of %d calls found where the compiler placed them\n",
                            path, applied, n);
                if (strcmp(renamed, src) != 0) {
                    if (check_mode) { printf("%s\n", path); rc = 1; }
                    else if (fmt_write_all(path, renamed) != 0) { fprintf(stderr, "ae fmt: cannot write %s\n", path); rc = -1; }
                    else { printf("%s\n", path); rc = 1; }
                }
                free(renamed);
            }
        }
        free(renames);
        free(src);
        return rc;
    }
    int changed = 0; const char* err = NULL;
    char* out = ae_format_source_changed(src, &changed, &err);
    if (!out) {
        fprintf(stderr, "ae fmt: %s: %s\n", path, err ? err : "format error");
        free(src);
        return -1;
    }
    int rc = 0;
    if (changed) {
        if (check_mode) { printf("%s\n", path); rc = 1; }
        else if (fmt_write_all(path, out) != 0) { fprintf(stderr, "ae fmt: cannot write %s\n", path); rc = -1; }
        else { printf("%s\n", path); rc = 1; }
    }
    free(src); free(out);
    return rc;
}

static int fmt_has_ae_ext(const char* name) {
    size_t n = strlen(name);
    return n > 3 && strcmp(name + n - 3, ".ae") == 0;
}

// Recurse into a file or directory, formatting every .ae file found. Hidden
// directories (`.git`, `.aether`, ...) are skipped.
static void fmt_walk(const char* path, int check_mode, int* n_changed, int* n_err) {
    struct stat st;
    if (stat(path, &st) != 0) { fprintf(stderr, "ae fmt: no such path: %s\n", path); (*n_err)++; return; }
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (!d) { fprintf(stderr, "ae fmt: cannot open dir: %s\n", path); (*n_err)++; return; }
        struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            size_t need = strlen(path) + 1 + strlen(e->d_name) + 1;
            char* child = (char*)malloc(need);
            if (!child) continue;
            snprintf(child, need, "%s/%s", path, e->d_name);
            struct stat cst;
            if (stat(child, &cst) == 0) {
                if (S_ISDIR(cst.st_mode)) {
                    if (e->d_name[0] != '.') fmt_walk(child, check_mode, n_changed, n_err);
                } else if (fmt_has_ae_ext(e->d_name)) {
                    int r = fmt_one_file(child, check_mode);
                    if (r == 1) (*n_changed)++; else if (r < 0) (*n_err)++;
                }
            }
            free(child);
        }
        closedir(d);
    } else {
        int r = fmt_one_file(path, check_mode);
        if (r == 1) (*n_changed)++; else if (r < 0) (*n_err)++;
    }
}

static char* fmt_read_stdin(void) {
    size_t cap = 8192, len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;
    char tmp[8192];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), stdin)) > 0) {
        if (len + n + 1 > cap) { while (len + n + 1 > cap) cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) { free(buf); return NULL; } buf = nb; }
        memcpy(buf + len, tmp, n); len += n;
    }
    buf[len] = '\0';
    return buf;
}

// `ae fmt [--check] [path...]`
//   No path: read stdin, write formatted source to stdout.
//   Paths:   format each .ae file (recursing directories) in place.
//   --check: do not write; list files that would change, exit 1 if any do.
static void fmt_usage(void) {
    printf("Usage: ae fmt [--check] [--short-names] [path...]\n"
           "  Format Aether source. With no path, reads stdin and writes stdout.\n"
           "  With paths, formats each .ae file (recursing into directories) in place.\n"
           "  --check        Do not write; list files that would change, exit 1 if any do.\n"
           "  --short-names  Instead of the layout, rewrite each call that names its module\n"
           "                 twice (`json.json_free(v)`) in the short form (`json.free(v)`),\n"
           "                 where the compiler resolves both to the same declaration. A\n"
           "                 file that does not compile keeps its names.\n");
}

static int cmd_fmt(int argc, char** argv) {
    int check_mode = 0;
    const char** paths = (const char**)malloc(sizeof(char*) * (size_t)(argc > 0 ? argc : 1));
    if (!paths) { fprintf(stderr, "ae fmt: out of memory\n"); return 2; }
    int npaths = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0 || strcmp(argv[i], "-c") == 0) {
            check_mode = 1;
        } else if (strcmp(argv[i], "--short-names") == 0) {
            g_fmt_short_names = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fmt_usage();
            free(paths);
            return 0;
        } else {
            paths[npaths++] = argv[i];
        }
    }

    if (g_fmt_short_names) {
        /* The compiler decides which names are one declaration. */
        if (npaths == 0) {
            fprintf(stderr, "ae fmt --short-names: name the files or directories to rewrite\n");
            free(paths);
            return 2;
        }
        discover_toolchain();
    }

    if (npaths == 0) {
#ifdef _WIN32
        /* Byte-exact like the in-place path (which opens files "rb"/"wb"):
         * in text mode the CRT turned every LF written to stdout into CRLF,
         * so `ae fmt < a.ae > b.ae` produced a CRLF file from an LF one and
         * an editor piping through the formatter got its line endings
         * changed on every save. */
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        char* src = fmt_read_stdin();
        if (!src) { fprintf(stderr, "ae fmt: cannot read stdin\n"); free(paths); return 2; }
        const char* err = NULL;
        char* out = ae_format_source(src, &err);
        if (!out) { fprintf(stderr, "ae fmt: %s\n", err ? err : "format error"); free(src); free(paths); return 2; }
        int changed = strcmp(src, out) != 0;
        if (!check_mode) fputs(out, stdout);
        free(src); free(out); free(paths);
        return (check_mode && changed) ? 1 : 0;
    }

    int n_changed = 0, n_err = 0;
    for (int i = 0; i < npaths; i++) fmt_walk(paths[i], check_mode, &n_changed, &n_err);
    free(paths);
    if (n_err > 0) return 2;
    return (check_mode && n_changed > 0) ? 1 : 0;
}

#ifdef _WIN32
/* The console's code pages as they were: it is the shell's, and ae gives
 * them back at exit, as a program does (runtime/aether_runtime.c). */
static UINT g_ae_console_out_cp, g_ae_console_in_cp;
static void ae_console_restore(void) {
    if (g_ae_console_out_cp) SetConsoleOutputCP(g_ae_console_out_cp);
    if (g_ae_console_in_cp) SetConsoleCP(g_ae_console_in_cp);
}
#endif

int main(int argc, char** argv) {
#if defined(__OpenBSD__)
    ae_resolve_self(argc > 0 ? argv[0] : NULL);
#endif
#ifdef _WIN32
    // Set UTF-8 console codepage so Aether programs can print Unicode correctly
    // on Windows CMD and PowerShell (default CP1252/OEM is not UTF-8).
    g_ae_console_out_cp = GetConsoleOutputCP();   // 0 with no console
    g_ae_console_in_cp = GetConsoleCP();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    atexit(ae_console_restore);
#endif
    /* Set only once this command enters a project to compile it; one an
     * enclosing ae left in the environment names another directory. */
    ae_unset_env("AETHER_DISPLAY_FROM");

    if (argc < 2) {
        print_usage();
        return 1;
    }

    /* #1333: --trace has to be known BEFORE the toolchain is resolved, not
     * when `ae build` parses its own flags. Toolchain setup decides has_lib
     * and, from it, whether to populate the from-source runtime list; flipping
     * has_lib afterwards left that list empty and the link failed on every
     * runtime symbol. Scanned across the whole argv because it is written
     * after the subcommand (`ae build --trace prog.ae`). */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--trace") == 0) { g_trace = true; break; }
    }

    // Parse global flags before command
    int cmd_idx = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            tc.verbose = true;
        } else {
            cmd_idx = i;
            break;
        }
    }

    const char* cmd = argv[cmd_idx];
    int sub_argc = argc - cmd_idx - 1;
    char** sub_argv = argv + cmd_idx + 1;

    // Parse verbose flag after command too
    for (int i = 0; i < sub_argc; i++) {
        if (strcmp(sub_argv[i], "-v") == 0 || strcmp(sub_argv[i], "--verbose") == 0) {
            tc.verbose = true;
        }
    }

    /* #2753: `ae <command> -h` / `--help` prints the command's usage and
     * does nothing else, answered here so that no command acts on its
     * arguments first (see print_command_help). */
    if (args_ask_for_help(sub_argc, sub_argv) && print_command_help(cmd)) {
        return 0;
    }

    // Commands that don't need toolchain
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        /* `ae help <script.ae>` — heuristic diagnostics for closure-DSL
         * config scripts (issue #414). The disambiguator checks whether
         * the next argv is a path ending in `.ae` that actually exists;
         * bare `ae help` falls through to the usage banner. */
        if (sub_argc > 0 && ae_help_is_script_target(sub_argv[0])) {
            /* Diagnose with the compiler a build of the script would use.
             * The helper's own search tried $AETHER_HOME/bin before the
             * aetherc beside this binary, so in a source tree with an
             * installed toolchain configured, `ae help` ran the installed
             * compiler while `ae build` ran the tree's. Resolve the
             * toolchain as every other command does and name it (AETHERC
             * is the helper's first choice), unless the caller did. */
            discover_toolchain();
            if (!getenv("AETHERC") && tc.compiler[0]) {
#ifdef _WIN32
                /* Whole (#2862): the compiler's path is up to 2047 bytes,
                 * and 1100 cut a long one. The CRT keeps the string. */
                _putenv(ae_path_printf("AETHERC=%s", tc.compiler));
#else
                setenv("AETHERC", tc.compiler, 0);
#endif
            }
            /* And its stdlib (#2544): the helper looked only under the
             * working directory and a few fixed prefixes, so with an
             * installed toolchain (<prefix>/share/aether) or a build run
             * from outside its checkout it had no export catalog. Named
             * the same way (AETHER_ROOT is its first choice). */
            if (!getenv("AETHER_ROOT") && tc.src_root[0]) {
#ifdef _WIN32
                char root_buf[sizeof(tc.src_root) + 16];
                snprintf(root_buf, sizeof(root_buf), "AETHER_ROOT=%s", tc.src_root);
                _putenv(root_buf);
#else
                setenv("AETHER_ROOT", tc.src_root, 0);
#endif
            }
            return ae_help_main(sub_argc, sub_argv);
        }
        print_usage();
        return 0;
    }
    if (strcmp(cmd, "version") == 0 || strcmp(cmd, "--version") == 0) {
        return cmd_version(sub_argc, sub_argv);
    }
    // Top-level version-management aliases (no toolchain needed). These
    // make the intuitive commands work instead of only the longer
    // "ae version install/use" forms.
    if (strcmp(cmd, "install") == 0) {
        return cmd_install(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "upgrade") == 0 || strcmp(cmd, "update") == 0) {
        return cmd_upgrade();
    }
    if (strcmp(cmd, "use") == 0) {
        if (sub_argc < 1) {
            fprintf(stderr, "Usage: ae use <version>   (e.g. ae use v0.231.0)\n");
            fprintf(stderr, "Run 'ae version list' to see installed/available versions.\n");
            return 1;
        }
        return cmd_version_use(sub_argv[0]);
    }
    if (strcmp(cmd, "init") == 0) {
        return cmd_init(sub_argc, sub_argv);
    }
    if (strcmp(cmd, "fmt") == 0) {
        return cmd_fmt(sub_argc, sub_argv);
    }
    /* Before discover_toolchain, which sets AETHER_HOME to the toolchain it
     * found: `ae toolchain` reads the user's AETHER_HOME to place its
     * installs (#3623). */
    if (strcmp(cmd, "toolchain") == 0) {
        return cmd_toolchain(sub_argc, sub_argv);
    }
    // All other commands need the toolchain
    discover_toolchain();

    if (strcmp(cmd, "bindgen") == 0) {
        if (sub_argc < 1 || strcmp(sub_argv[0], "consts") != 0) {
            ae_bindgen_usage(stderr);
            return 1;
        }
        /* The same C compiler the build uses; on Windows this is the
         * WinLibs gcc ensure_gcc_windows resolves. */
#ifdef _WIN32
        if (!ensure_gcc_windows()) return 1;
        return ae_bindgen_consts(s_gcc_cmd, sub_argc - 1, sub_argv + 1);
#else
        return ae_bindgen_consts("cc", sub_argc - 1, sub_argv + 1);
#endif
    }
    if (strcmp(cmd, "run") == 0)      return cmd_run(sub_argc, sub_argv);
    if (strcmp(cmd, "build") == 0)    return cmd_build(sub_argc, sub_argv);
    if (strcmp(cmd, "check") == 0)    return cmd_check(sub_argc, sub_argv);
    if (strcmp(cmd, "inspect") == 0)  return cmd_inspect(sub_argc, sub_argv);
    if (strcmp(cmd, "pad") == 0)      return cmd_pad(sub_argc, sub_argv);
    if (strcmp(cmd, "test") == 0)     return cmd_test(sub_argc, sub_argv);
    if (strcmp(cmd, "examples") == 0) return cmd_examples(sub_argc, sub_argv);
    if (strcmp(cmd, "add") == 0)      return cmd_add(sub_argc, sub_argv);
    if (strcmp(cmd, "cache") == 0)    return cmd_cache(sub_argc, sub_argv);
    if (strcmp(cmd, "cflags") == 0)   return cmd_cflags(sub_argc, sub_argv);
    if (strcmp(cmd, "repl") == 0)     return cmd_repl();
    if (strcmp(cmd, "checksec") == 0) return cmd_checksec(sub_argc, sub_argv);
    if (strcmp(cmd, "lib-info") == 0) return cmd_lib_info(sub_argc, sub_argv);
    if (strcmp(cmd, "lib-path") == 0) return cmd_lib_path(sub_argc, sub_argv);

    fprintf(stderr, "Unknown command '%s'. Run 'ae help' for usage.\n", cmd);
    return 1;
}
