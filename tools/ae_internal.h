#ifndef AE_INTERNAL_H
#define AE_INTERNAL_H

#include <stdio.h>   // ae_report_newer_release takes a FILE*

/* Shared surface between the `ae` driver's translation units (#1221).
 * ae.c was one 8.5k-line TU, so any edit recompiled everything; command
 * clusters now move into their own ae_*.c files and reach the driver's
 * state through this header. Everything here is one-program-internal:
 * external linkage exists only so the TUs can link together. */

#include <stdbool.h>
#include <stddef.h>
#include <limits.h>  // INT_MIN, for AE_SPAWN_FAILED

#include "../compiler/aether_lib_path.h"

/* Aether `int` wraps; C `int` overflow is undefined. -fwrapv is what closes
 * that gap, and it belongs on every command line that compiles generated C.
 *
 * docs/language-reference.md (W1003) already states the contract: a constant
 * fold "wraps exactly as the runtime would", specifically so that the literal
 * form and the same expression written over `int` variables cannot disagree.
 * Without this flag they did, from -O2 upward. GCC 15.2 folded
 *
 *     g_seed = (g_seed * 1103515245 + 12345) & 0x7FFFFFFF
 *
 * down to a three-value cycle: the mask proves g_seed >= 0, "a signed multiply
 * does not overflow" then proves g_seed <= 2^31 / 1103515245, and value-range
 * propagation takes it from there. `ae run` was unaffected (-O0), so the
 * miscompile reached shipped binaries only -- #1957, found as a black window in
 * ae3d's black_hole example, whose 200,000 particles were all seeded from the
 * collapsed generator.
 *
 * Every GCC and Clang the project targets accepts it, zig cc included. What it
 * costs is a narrow class of loop optimisations that rely on a signed
 * induction variable not wrapping; the shape most exposed to that -- a 200M
 * iteration `int` loop doing multiply, divide and modulo -- measured 199 ms
 * either way on GCC 15.2 x86_64. The hand-written runtime is compiled by the
 * Makefile, not through here, and is unaffected: signed overflow there is a
 * bug rather than a defined operation.
 *
 * -ffp-contract=off (#4092): each float operation is rounded on its own, as
 * in Rust, Zig and Java. Clang's default (`on`) turns `a * b + c` written as
 * one C expression into llvm.fmuladd, which -O2 folds fused on known values
 * even where the target has no FMA, and GCC's (`fast` in its GNU modes)
 * fuses wherever the target has FMA. So `ae run` (-O0) and `ae build` (-O2)
 * printed different bits for one program: 0.1 * 10.0 + -1.0 was 0 and
 * 5.55e-17. The generated C pins it for Clang too (#pragma STDC FP_CONTRACT
 * OFF), for a build that compiles it without these flags. A build that wants
 * fusion asks for it: the user's cflags come after this, and Clang ignores
 * the pragma under -ffp-contract=fast. One site asks with math.fma(a,b,c). */
#define AETHER_WRAP_CFLAGS " -fwrapv -ffp-contract=off"

/* The defines libaether.a is always built with (the Makefile's
 * AETHER_REQUIRED_CFLAGS) that change what a runtime or std file compiles to.
 * Without AETHER_HAS_SANDBOX, runtime/aether_sandbox.c compiles to nothing and
 * aether_sandbox.h's check becomes a macro that allows everything
 * (docs/install-layout.md). A cross build compiles the runtime with them, and
 * `ae cflags` prints them, so a build that compiles the runtime from the
 * MANIFEST against the archive's std (the cross-language benchmarks, aeb) gets
 * the archive's configuration: the benchmarks' link failed on
 * aether_sandbox_check_slow, called from the archive's std.os and compiled out
 * of their runtime. */
#define AETHER_REQUIRED_DEFINES "-DAETHER_HAS_SANDBOX"

/* #3574: Clang refuses C nested past a fixed bracket depth, 256 unless
 * -fbracket-depth raises it, and blocks nest in the C as deep as in the
 * source, which the parser takes 512 levels deep. AETHER_C_BRACKET_DEPTH is
 * what the C of any program the parser takes stays within. A Clang driver
 * gets it on every command line that compiles generated C: emcc and zig cc
 * are Clang always (AETHER_CLANG_DEPTH_CFLAGS); a native compiler is asked
 * whether it takes the option (ae.c, bracket_depth_flags). GCC has no such
 * limit and refuses the option. The flag changes no binary, only whether
 * the C builds, so the build cache key does not read it. */
#include "../compiler/parser/parse_limits.h"
#define AE_DEPTH_TEXT_(x) #x
#define AE_DEPTH_TEXT(x) AE_DEPTH_TEXT_(x)
#define AETHER_CLANG_DEPTH_CFLAGS " -fbracket-depth=" AE_DEPTH_TEXT(AETHER_C_BRACKET_DEPTH)

typedef struct {
    char root[1024];           // Aether root directory (dev: repo root;
                               // installed: the PREFIX, e.g. ~/.local)
    /* Where the runtime/std SOURCES actually live. Dev mode: same as root.
     * Installed: root + "/share/aether", because install.sh puts them there.
     *
     * This exists because `root` alone is ambiguous and every consumer had to
     * remember to append share/aether/ in installed mode. The native path did;
     * the --target=wasm source and include lists did not, so an installed `ae`
     * looked for every runtime .c one directory too high and emcc reported a
     * wall of "No such file or directory". Resolving it once removes the
     * question from the call sites. */
    char src_root[1024];
    char compiler[2048];       // Path to aetherc (root + /bin/aetherc = up to 1036 bytes)
    char lib[1024];            // Path to libaether.a (if exists)
    char*  include_flags;      // -I flags for GCC. Heap-grown: a fixed ceiling
                               // silently dropped entries once the install
                               // prefix was long enough (153 dirs under a
                               // /var/folders/.../T/tmp.XXXX/ path overflow
                               // 16 KB), and a build could then fail to find
                               // headers that are present.
    size_t include_flags_cap;  // bytes allocated for include_flags
    char*  runtime_srcs;       // Runtime .c files, source build. Heap-grown
                               // for the same reason as include_flags: 91
                               // MANIFEST paths under a 60-char prefix pass
                               // 8 KB, and the overflow used to silently
                               // substitute a shorter hand-written list.
    size_t runtime_srcs_cap;   // bytes allocated for runtime_srcs
    bool has_lib;              // Whether precompiled lib exists
    bool dev_mode;             // Running from source tree
    bool verbose;              // Verbose output
    /* Lib-search path forwarded to aetherc as one `--lib <dir>` flag
     * per entry. Stored as an array (rather than a separator-string
     * buffer) so we never re-construct a `dir1:dir2:dir3` string that
     * has to survive shell quoting through system() — cmd.exe and
     * MSYS2 between them mangle `;`-separated quoted strings unevenly,
     * and one-flag-per-entry sidesteps the entire surface. Each
     * `--lib X` from the user is parsed: if `X` is itself a separator-
     * string, each piece is appended; if it's a single directory, it's
     * appended verbatim. Issue #413. */
    char* lib_dirs[AETHER_LIB_DIRS_MAX];   /* heap, any length (#2539) */
    int  lib_dir_count;
} Toolchain;

extern Toolchain tc;

/* Resolves `tc` (root, compiler path, include flags). Exported so
 * `ae --version` can report the aetherc it would actually run. */
void discover_toolchain(void);
extern char s_cache_dir[512];   /* resolved once by init_cache_dir (ae_cache.c) */

/* ae.c helpers shared across TUs. */
/* Size of a built compiler/linker command line. One definition, because the
 * REPL had its own 16 KB array while everything else used this: a build path
 * long enough to push the command past 16 KB truncated it mid-argument, and
 * the compiler then failed with "no input files" (#1974). */
#define AE_CMD_BUF 65536

/* run_cmd* returns this when the program could NOT BE STARTED -- as opposed
 * to started and failed. A child's own status can be any int, including -1
 * (a Windows child exiting 0xFFFFFFFF), so the two cases need a value no
 * child can hand back. The runner prints the reason at the moment it has it;
 * callers only need to know the compile never began. */
#define AE_SPAWN_FAILED INT_MIN

/* How ae runs one of its PowerShell scripts on Windows, through cmd.exe
 * (system()), the script's path to follow, quoted. PowerShell 7 exports its
 * own module path, and Windows PowerShell started under it (ae run from a
 * pwsh terminal, or from a CI step) loads 7's modules: 7's Expand-Archive
 * calls an overload of ExtractToDirectory that Windows PowerShell's .NET
 * lacks, and the WinLibs install failed ("Cannot find an overload for
 * ExtractToDirectory", #4013). Cleared for the child alone, Windows
 * PowerShell makes its own; ae's environment, which the programs it runs
 * inherit, keeps it. */
#define AE_POWERSHELL_FILE \
    "set \"PSModulePath=\" & powershell -NoProfile -ExecutionPolicy Bypass -File"

int  run_cmd_show_warnings(const char* cmd);
int  run_cmd_capture_stdout(const char* cmd, const char* path);
int  run_cmd_capture_all(const char* cmd, const char* path);   /* stdout and stderr (#3806) */
/* #3842: run_cmd_capture_stdout in two halves, so a probe runs while ae does
 * other work: _start spawns `cmd` with its stdout into `path` and does not
 * wait; _wait waits and returns what run_cmd_capture_stdout would have.
 * _start returns 0, with nothing started, where it cannot spawn this way
 * (the caller runs the command whole instead). */
typedef struct {
    long long handle;   /* the process (a HANDLE on Windows, a pid elsewhere) */
    int running;
} AeChild;
int  run_cmd_capture_stdout_start(const char* cmd, const char* path, AeChild* child);
int  run_cmd_capture_stdout_wait(AeChild* child);
void dump_captured_stdout(const char* path);
bool path_exists(const char* path);
void mkdirs(const char* path);
const char* get_cflags(void);
/* True when `ae build --size` was given: the cross backend uses it to add
 * -Oz -g0 and link-time stripping. `zig cc` emits DWARF by default even at
 * -O2, so without -g0 a cross artifact is overwhelmingly debug info. */
bool ae_build_size_mode(void);
/* The imported libraries of this build, as link arguments; "" for none. */
const char* ae_import_link_flags(void);
/* The soname of an ELF library linked as `out_file`, or NULL for a file name
 * a linker flag cannot carry. */
const char* ae_library_soname(const char* out_file);
const char* ae_stack_check_cflags(void);   /* " -f...", or "" without --stack-check */

/* `ae checksec` (#1646): report the hardening a linked artifact carries.
 * Implemented in tools/ae_checksec.c. */
int cmd_checksec(int argc, char** argv);
/* Its usage, for `ae checksec --help` (#2753). */
void ae_checksec_usage(void);
const char* get_home_dir(void);
bool get_exe_path(char* buf, size_t size);
bool dir_exists(const char* path);
void macos_prepare_binary(const char* path);

const char* get_temp_dir(void);
/* This process's private temp directory (mode 0700, a name no one can
 * guess, removed at exit) and a file name inside it (#3745). Every temp
 * file ae writes and then reads, compiles or runs goes there. */
const char* ae_private_temp_dir(void);
int ae_private_temp_path(char* out, size_t out_size, const char* name);
/* A release tag or version: letters, digits, '.', '-', '_' and '+', and
 * not "." or "..". Anything that reaches a URL, a path or a command line
 * as a version is checked against it first (#3744). */
int ae_version_ok(const char* v);
int aetherc_capture_stdout(const char* arg1, const char* in_path,
                           const char* extra_flag,
                           char* out, size_t out_sz);
/* The same into a heap string of any length (*out, for free()), which is
 * always set. `arg2_or_null` is the output path, the null device when NULL. */
int aetherc_capture_stdout_whole(const char* arg1, const char* in_path,
                                 const char* arg2_or_null, char** out);
/* Replaces `path` with `tmp`, also where rename will not replace a file. */
int ae_replace_file(const char* tmp, const char* path);

/* ae_pad.c: `ae pad`, the struct layout report (#3775). */
int  cmd_pad(int argc, char** argv);
void ae_pad_usage(FILE* out);

int  run_cmd(const char* cmd);
int  run_cmd_quiet(const char* cmd);
/* The file a spawn of `prog` would run: a name with a directory part as it
 * stands, a bare one looked up on PATH as the spawn looks it up. A string the
 * caller frees, or NULL when there is none (tools/ae_cache.c). */
char* ae_resolve_program(const char* prog);
void build_aetherc_cmd(char* cmd, size_t cmd_size,
                       const char* input, const char* output);
void build_gcc_cmd(char* cmd, size_t size,
                   const char* c_file, const char* out_file,
                   bool optimize, const char* extra_files);
/* `c_file` compiled -fsyntax-only as a build compiles it, then `extra`. */
void build_syntax_check_cmd(char* cmd, size_t size, const char* c_file, const char* extra);

/* ae_version.c — version manager (list/install/switch releases). */
int cmd_version(int argc, char** argv);
/* The list of `ae version` subcommands, for `ae version` and its --help. */
void ae_version_subcommands(FILE* out);
/* Download a URL to a path / unpack an archive into a directory. Both
 * shell out to whatever the platform has (curl or wget; tar or
 * Expand-Archive) and return 0 on success. Shared with `ae add`'s
 * release-artifact path (#1360). */
int ae_download(const char* url, const char* dest);
int ae_download_ex(const char* url, const char* dest, int max_seconds);
void ae_report_newer_release(FILE* out);
int ae_extract(const char* archive, const char* dest_dir);
int cmd_version_use(const char* version);
int cmd_install(int argc, char** argv);
int cmd_upgrade(void);

/* Delete a directory tree. Symlinks, and on Windows junctions, are removed
 * as links, never followed (ae.c). */
void ae_remove_tree(const char* path);

/* ae_toolchain.c: `ae toolchain zig` fetches and verifies the pinned Zig
 * (#3623). */
int  cmd_toolchain(int argc, char** argv);
void ae_toolchain_usage(FILE* out);

/* ae_repl.c — the interactive REPL. */
int cmd_repl(void);

/* ae_cache.c — build cache (content-hashed keys, publish, GC, ae cache). */
int  cache_publish(const char* tmp_path, const char* final_path);
/* The size cap (AETHER_CACHE_MAX_MB, default 5120, 0 = unlimited) and its
 * least-recently-used eviction; a hit touches its slot so use, not build
 * time, orders eviction. */
unsigned long long cache_max_bytes(void);
void cache_touch(const char* path);
void cache_touch_depfile(const char* ae_file);   /* the entry's depfile, on a hit */
int  cache_enforce_limit(const char* keep, int force);
void cache_usage(unsigned long long* bytes, int* slots);
void remove_dsym_bundle(const char* exe_path);
void gc_stale_cache_tmp(const char* dir);
void init_cache_dir(void);
void tc_lib_dir_append(const char* spec);
/* AETHER_LIB_DIR into tc.lib_dirs when no --lib was typed, once per command,
 * before anything else joins the chain (ae.c). */
void tc_lib_dirs_seed_from_env(void);
/* #3504: lib/ then tc.lib_dirs, into `out` (AETHER_LIB_DIRS_MAX + 1); the count. */
int  tc_lib_chain(const char** out);
/* #3842: start the C compiler's `--version` run (part of every cache key)
 * now, to be waited for when a key is put together; a command that will
 * make a key calls this where it begins. */
void cache_ccid_start(void);
/* 0 means do not cache this build: the source cannot be read, memory ran
 * out (a NULL `extra_salt` included, #2546), or a source tree walk could not
 * see every file (#2538). The build still has aetherc write its manifest,
 * and the key made from that needs no walk. */
unsigned long long compute_cache_key(const char* ae_file, const char* extra_files,
                                     const char* opt_level, const char* extra_salt);
/* #3599: whether looking `ae_file` up in the build cache can find anything.
 * A build publishes under the key its depfile gives (#2500), so the key a
 * source with no depfile yet makes by walking directory trees names no entry,
 * unless some build had to publish under such a key (cache_note_published).
 * A build skips the lookup, and the walk, when this says no. */
int cache_lookup_can_hit(const char* ae_file);
/* #3599: after publishing an entry under the key the last compute_cache_key
 * made: record it when that key came from a tree walk, so that later lookups
 * of sources with no depfile walk again and can find it. */
void cache_note_published(void);
/* #3600: the remembered answer (1 yes, 0 no) of compiler probe `what` for the
 * compiler command `cc`, or -1 when none is remembered. It is kept per C
 * compiler identity (the cache key's) in the cache directory; `what` names
 * the question and anything else its answer depends on. */
int cache_probe_memo_get(const char* cc, const char* what);
void cache_probe_memo_put(const char* cc, const char* what, int answer);
/* #3813: the key of the runtime compiled from source for compiler `cc` with
 * `cflags` from the sources `srcs`, cached as an archive; 0 for none. */
unsigned long long cache_runtime_key(const char* cc, const char* cflags, const char* srcs);
/* The identity of the build's C compiler, as the cache key folds it (the
 * command, the programs it runs by content, the first line of its
 * --version); 0 when it is not known. `ae cache ccid` prints it, and `make`
 * records it beside libaether.a. */
unsigned long long cache_c_compiler_id(void);
/* #3813: libaether.crt beside tc.lib: the C runtime's name into `name`, the
 * mingw-w64 major (-1 for none) and the identity of the compiler that built
 * the archive (0 for none). 1 when the record names a runtime, else 0. */
int cache_crt_record_read(char* name, size_t namesz, int* mingw, unsigned long long* built_by);
/* What archive_crt_check decided for this compiler, record, header and
 * cflags, remembered in the cache directory: 1 the runtime is compiled from
 * source, 0 the archive is linked, -1 not known. */
int  cache_crt_decision_get(void);
void cache_crt_decision_put(int from_source);
/* ae.c: whether this build compiles the runtime from source (no archive,
 * --trace, or an archive on another C runtime), as the build decides it;
 * and whether the archive was refused for its C runtime. */
int ae_runtime_from_source(void);
int ae_archive_crt_refused(void);
/* #3600: "<path> <size> <mtime ns>" of the file `name` beside the program
 * `prog` (its first word, looked up on PATH): 1, or 0 when either is not
 * found. */
int cache_file_beside_program(const char* prog, const char* name, char* out, size_t outsz);
/* $AE_CC, else $CC, else NULL: the C-backend compiler the user picked (ae.c).
 * The cache key folds in the compiler it names (#2477). */
const char* c_backend_env_override(void);
/* The GCC flags a compile of generated C with compiler `cc` takes (ae.c):
 * the relation limit (#3848) on every build and the inlining budget (#3779)
 * on an optimising one, when `cc` is a GCC that takes them, else "". `cc`
 * is asked once and the answer kept by its identity. The native build and
 * the cross build (ae_cross.c) both ask this. */
const char* gcc_inline_budget_flags(const char* cc, bool optimize);
/* The extra C sources of a build (--extra, [[bin]] extra_sources) travel as
 * ONE space-separated string that goes onto the compiler command as-is. A
 * path with a space is stored double-quoted, so the shell sees one argument;
 * every reader goes through extras_next, which strips the quotes again. Two
 * functions, one format: appending a raw path elsewhere reintroduces the
 * split at the space. extras_append returns 0 when the buffer is full (the
 * path was dropped); extras_next returns 0 at the end of the list. */
int extras_append(char* list, size_t cap, const char* path);
int extras_next(const char** cursor, char* out, size_t out_size);
/* A module's @cflags/@pkg_config reach its own @source files only (ae.c). */
int has_source_flags_lines(const char* c_file);
char* get_aether_include_dirs(const char* c_file);
char* compile_module_sources_apart(const char* cc, const char* base,
                                   const char* c_file, const char* srcs);
char* extras_without_module_sources(const char* extra, const char* srcs);
/* The `// aether-source:` lines of a generated C file (#2125): the C files the
 * modules of the import closure ship, as a quoted space-separated list ready
 * for a compile command, "" when there are none. Kept for the process and
 * valid until the next call; NULL when out of memory, after saying so. */
const char* get_aether_source_files(const char* c_file);
/* The --extra / extra_sources list followed by the module-declared sources,
 * each file once however it is spelled (a file named on the command line and
 * declared by an imported module's @source is compiled a single time). The
 * native and cross build paths both build their source list with this. Of
 * any length; kept for the process and valid until the next call; NULL when
 * out of memory, after saying so. */
const char* merge_source_lists(const char* extra, const char* module_sources);
/* The `-I"<dir>"` flags for the modules that declared a `@c_include`, read
 * from the generated C's `// aether-include:` lines (#1986). "" when none.
 * Kept for the process and valid until the next call; NULL when out of
 * memory, after saying so. */
const char* get_aether_include_flags(const char* c_file);
/* The toolchain's runtime and std include flags (tc.include_flags), built
 * on first use (#3834). Never NULL. */
const char* tc_include_flags(void);
/* #1882: the stable depfile slot for an entry source and the --lib
 * directories, under the cache dir. compute_cache_key folds it for exact,
 * tree-walk-free invalidation. */
void cache_depfile_path(const char* ae_file, char* out, size_t outsz);
/* #4269: the manifest of the build under way. _begin names the file aetherc
 * is to write it to (--emit-deps), this process's own, and keys are made from
 * that file until _place moves it to the source's slot, or _drop or the end
 * of the process removes it. */
void cache_manifest_begin(const char* ae_file, char* out, size_t outsz);
void cache_manifest_place(void);
void cache_manifest_drop(void);
/* Whether every file this build's manifest names still holds the text aetherc
 * compiled, and none it looked for in vain has appeared. Asked after the key
 * is made: a key made from an edited file must not name a program compiled
 * from the file as it was. */
int cache_manifest_is_current(void);

/* ae_cross.c — cross-compilation via the zig cc backend (#1105), plus the
 * Xcode/xcrun backend for Apple targets that zig cannot serve. */
const char* cross_target_to_zig(const char* t);
int cross_target_os_arch(const char* t, const char** os, const char** arch);
const char* cross_target_platform(const char* t);
/* ae.c: a module's @pkg_config --libs ("" for none; NULL when the build
 * cannot go on, said), and whether an @link token is one the toolchain
 * links itself (the optional capability libraries, -lm/-ldl/-lpthread, and
 * the archives contrib.sqlite and contrib.xmp build or stage). */
const char* get_aether_module_libs(const char* c_file);
bool ae_link_token_managed(const char* tok, size_t len);
int ae_module_flags_key(const char* flags_file, unsigned long long* h);
bool cross_target_is_apple(const char* triple);
bool cross_target_uses_xcode(const char* triple);
const char* cross_apple_sdk(const char* triple);
bool cross_uses_unsupported_module(const char* file, char* which, size_t wsz);
/* #1648: compile one generated .c to a target-format object (zig cc -c),
 * without assembling or linking the runtime. Backs `--emit=obj --target=`. */
/* The --export=/--exports= list for a wasm --emit=lib link, comma-separated
 * and empty when the caller gave none (in which case the catalog is used).
 * Owned by ae.c. */
extern char g_wasm_exports[8192];

/* Export NAMES (mangled, newline-separated) for a wasm --emit=lib. Shared by
 * both wasm backends so the zig (-Wl,--export=) and emcc
 * (-sEXPORTED_FUNCTIONS) spellings cannot derive different sets. A string
 * the caller frees, with the count in *count; NULL when out of memory,
 * after saying so. */
char* wasm_collect_export_names(const char* c_file, const char* explicit_list,
                                int* count);

int  run_cross_compile_obj(const char* c_file, const char* obj_file,
                           bool optimize, const char* ztriple);
/* #1901, #2335: resolve [dependencies] from aether.toml, and each
 * dependency's own, onto the module search path, honouring [patch] and
 * --override. Safe with no manifest. Returns -1 when one package resolves
 * to two places (the error is printed); the command should stop. */
int ae_resolve_dependencies(void);
void ae_dep_override_append(const char* spec);

/* contrib.sqlite from the pinned amalgamation the toolchain ships (#1372):
 * compile the veneer and the (cached) amalgamation with `cc_cmd` for `tag` (a
 * target triple, or "host") and append both objects, quoted, to `link_objs`.
 * `objdir` NULL caches the veneer too. False, having said why, on failure. */
bool ae_vendored_sqlite(const char* base, const char* tag,
                        const char* cc_cmd, const char* flags,
                        const char* objdir,
                        char* link_objs, size_t link_sz);

/* contrib.xmp from the pinned libxmp source the toolchain ships: compile
 * each of libxmp's sources (cached one slot apiece) and the veneer with
 * `cc_cmd` for `tag`, archive libxmp with `ar_cmd` (in `objdir`, or cached
 * when it is NULL), and append the veneer and the archive, quoted, to
 * `link_objs`; with `obj_list`, append the objects themselves there too.
 * False, having said why, on failure. */
bool ae_vendored_xmp(const char* base, const char* tag,
                     const char* cc_cmd, const char* ar_cmd, const char* flags,
                     const char* objdir,
                     char* link_objs, size_t link_sz,
                     char** obj_list, size_t* obj_cap);

int  run_cross_build(const char* c_file, const char* out_file,
                     bool optimize, const char* extra_files,
                     const char* ztriple, bool emit_lib, bool emit_staticlib);

#endif /* AE_INTERNAL_H */
