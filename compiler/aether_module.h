#ifndef AETHER_MODULE_H
#define AETHER_MODULE_H

#include "ast.h"
#include "aether_lib_path.h"  /* AETHER_LIB_DIRS_MAX, AETHER_LIB_PATH_SEP_CHAR */
#include "aether_strmap.h"

// Module system for Aether
// Supports: import/export, package management

// #3545: a list of names, as long as what it lists needs. #3546: with an
// index of them, so asking whether a name is listed is one probe.
typedef struct {
    const char** names;
    int count;
    int cap;
    StrMap index;
} ModuleNames;

// Module structure
typedef struct {
    char* name;           // Module name (e.g., "game.player")
    char* file_path;      // Path to source file
    ASTNode* ast;         // Parsed AST
    char** exports;       // Exported symbols
    int export_count;
    char** imports;       // Imported modules
    int import_count;
    // #2209: the namespace this module's merged symbols are prefixed with
    // (`<ns>_<name>`). The last path segment when no other loaded module
    // shares it, else the full path with dots as underscores, so two
    // modules ending in `vk` never share one namespace. A shipped module
    // (`std.*`, `contrib.*`) always keeps its last segment: its C symbols
    // are compiled under that prefix and cannot move (#2190). Assigned by
    // module_assign_namespaces once every module is loaded; NULL before.
    char* ns;
    // #2607: the instruction set this copy of a module is compiled for
    // ("avx2"), when an `@target("avx2") import m as alias` loaded it. Such
    // a copy is registered under its own name (`m__avx2`), so it has its own
    // namespace and functions beside the plain `m`; codegen emits its
    // functions inside a region compiled for the target. NULL for every
    // ordinary module.
    char* lane_target;
    // #3545: the names the module declares, which the merge renames a
    // merged body's references to: its functions, and its constants with
    // its faults' members. Collected from `ast` when a merge first asks
    // (names_ast and names_children say which AST they were read from),
    // sized by the module, and freed with it.
    ModuleNames func_names;
    ModuleNames const_names;
    const ASTNode* names_ast;
    int names_children;
} AetherModule;

// Module registry
typedef struct {
    AetherModule** modules;
    int module_count;
    int module_capacity;
    // Source file directory for relative resolution, with its trailing
    // slash: a heap copy of any length (#2543), NULL or "" when none.
    char* source_dir;
    // #3103: 1 while a module's own imports are resolved (source_dir is
    // that module's directory), 0 for the entry program's.
    int source_is_module;
    // Lib-search path: an ordered list of directories (PATH-style),
    // searched left-to-right; first hit wins. Issue #413. Default is
    // a single entry, `"lib"`, populated at registry init. Each entry
    // is a heap copy of any length (#2539); the count tracks how many
    // slots are live.
    char* lib_dirs[AETHER_LIB_DIRS_MAX + 1];   /* lib/ first, then up to AETHER_LIB_DIRS_MAX more (#3504) */
    int  lib_dir_count;
} ModuleRegistry;

// Global module registry
extern ModuleRegistry* global_module_registry;

// Module management
void module_registry_init(void);
void module_registry_shutdown(void);

AetherModule* module_create(const char* name, const char* file_path);
void module_free(AetherModule* module);

// Module registration
void module_register(AetherModule* module);
AetherModule* module_find(const char* name);

/* #2209: per-module namespaces. `module_assign_namespaces` gives every
 * registered module its `ns` (see AetherModule.ns); module_orchestrate
 * calls it once all imports are loaded. `module_namespace_of` is the
 * namespace a module path's merged symbols carry: the assigned `ns` for a
 * registered module, the last path segment for anything else (the
 * pre-#2209 rule, so an unregistered path still prefixes as before).
 * `module_find_by_namespace` finds a module by its full name, its `ns`, or
 * — last — its bare last segment (the first such match), which is what a
 * qualified `ns.name` use carries. */
void module_assign_namespaces(void);
/* #3546: the first extern named `name` among a module AST's top-level
 * declarations (an export unwrapped), or NULL; from the AST's index, so a
 * lookup per call does not walk the module. */
ASTNode* module_ast_extern_named(const ASTNode* ast, const char* name);
const char* module_namespace_of(const char* module_path);
AetherModule* module_find_by_namespace(const char* ns);
/* The last `.`-separated segment of a module path ("a.timing" -> "timing"):
 * the prefix code writes for an unaliased import, whatever `ns` the module
 * was given to keep it apart from another with the same last segment. */
const char* module_last_segment(const char* path);
/* The registered module whose source is `file_path` (compared as files, not
 * spellings), or NULL. */
AetherModule* module_find_by_file(const char* file_path);
/* #2297: a package built as one --emit=lib library (`--lib-package <pkg>`).
 * module_in_lib_package: is `m` named `<pkg>` or `<pkg>.<...>`?
 * module_lib_package_module_of: the package module a merged declaration
 * came from (by its source_file), or NULL. */
void module_set_lib_package(const char* pkg);
const char* module_lib_package(void);
int module_in_lib_package(const AetherModule* m);
AetherModule* module_lib_package_module_of(const ASTNode* decl);

/* Module-scoped struct types: each module's struct is merged and emitted
 * as `<ns>_<Name>` (ast_struct_source_name maps it back). Called before the
 * merge: in an `--emit=lib` build a struct its module exports keeps its
 * plain C name. */
void module_set_emit_lib(int on);
int module_emits_lib(void);
/* #4274: name the program's own functions and `@extern`s that share a builtin's
 * name, and every reference to them, as an import of the file would: codegen
 * and the checker know a builtin's call by its name, so `release(&h)` beside
 * the file's own `release(h: *Held)` was the builtin's. The written name is
 * kept (ast_written_name) for C, the library's interface and messages. A
 * program's function of such a name is left for the checker, which refuses it
 * (#2073). After the merge and the `when`s, before the checker. */
void module_name_own_builtins(ASTNode* program);
/* A package library's C name for `name` of module `path`:
 * `<path, dots as _>__<name>` (malloc'd). */
char* module_qualified_cname(const char* path, const char* name);
/* The module whose struct is emitted as `cname`; NULL for the program's
 * own, or none. */
const char* module_struct_owner(const char* cname);
const char* module_enum_owner(const char* cname, const char** source);   /* #4260 */
/* Does the type name written in module `m`'s own AST (`qualifier` NULL for a
 * bare one) name a struct or enum its module still declares? (#4290) */
int module_names_declared_type(AetherModule* m, const char* name, const char* qualifier);
/* Does module `m` define a function or builder named `name`? */
int module_defines_function_named(AetherModule* m, const char* name);

// Import/export handling
void module_add_export(AetherModule* module, const char* symbol);
void module_add_import(AetherModule* module, const char* module_name);
int module_is_exported(AetherModule* module, const char* symbol);
/* #2172: exported as `name` or as the prefixed `<leaf>_name` a qualified
 * call resolves to. What export enforcement asks. */
int module_exports_symbol(AetherModule* module, const char* name);
/* Does `module` declare `name` at all, exported or not: a function, an
 * extern, a constant or a type, under `name` or `<leaf>_name`? */
int module_declares_name(AetherModule* module, const char* name);
int module_glob_binds(AetherModule* module, const char* name);
/* #924: if `module` re-exports `symbol` (lists it in `exports` but imports
 * it from elsewhere), return the module that actually defines it (resolved
 * transitively). NULL when `module` itself is the definer. */
AetherModule* module_resolve_reexport(AetherModule* module, const char* symbol);
/* #2978: when the module whose namespace is `ns` defines a function, a
 * builder or an `@extern` whose Aether name is `name`, the C name the merge
 * gives it, malloc'd for the caller to free: `<ns>_<name>`, or
 * `ae_<ns>_<name>` for a function whose `<ns>_<name>` is one of the module's
 * bare externs. NULL when the module defines no such name. */
char* module_function_c_name_dup(const char* ns, const char* name);
/* #2614: may code written in the module registered as `module_name` qualify
 * a name with namespace `ns`? Its own namespace and the namespaces of the
 * modules it imports, in any form; not a module some other module of the
 * program imports. */
int module_sees_namespace(const char* module_name, const char* ns);
/* #2631: the last segment a module file is imported under (its namespace in
 * a build): `<dir>/module.ae` is `<dir>`, `<name>.ae` is `<name>`. Written
 * into `buf` and returned; "" when the path names no `.ae` file. */
const char* module_leaf_of_file(const char* path, char* buf, size_t cap);

// Dependency graph
typedef struct DependencyNode {
    char* module_name;
    struct DependencyNode** dependencies;
    int dependency_count;
    int visited;  // For circular detection
    int in_stack; // For circular detection
} DependencyNode;

typedef struct {
    DependencyNode** nodes;
    int node_count;
} DependencyGraph;

DependencyGraph* dependency_graph_create(void);
void dependency_graph_free(DependencyGraph* graph);
DependencyNode* dependency_graph_add_node(DependencyGraph* graph, const char* module_name);
void dependency_graph_add_edge(DependencyGraph* graph, const char* from, const char* to);
int dependency_graph_has_cycle(DependencyGraph* graph);
DependencyNode* dependency_graph_find_node(DependencyGraph* graph, const char* module_name);

// Package manifest (aether.toml)
typedef struct {
    char* package_name;
    char* version;
    char* author;
    char** dependencies;
    int dependency_count;
} PackageManifest;

PackageManifest* package_manifest_load(const char* path);
void package_manifest_free(PackageManifest* manifest);

// Module orchestration — call between parsing and type checking
// Set the source file directory so module resolution can search lib/ relative to it.
void module_set_source_dir(const char* source_path);

// Set the lib search path for module resolution. The argument may be
// a single directory (`"lib"`, `".aeb"`) or a PATH-style list (e.g.
// `"./lib:~/aether-libs"` on POSIX, `"./lib;C:/aether-libs"` on
// Windows). Each entry is appended to the search list in order; the
// list is RESET on every call so passing a single path overrides any
// existing entries. Use `module_add_lib_dir` to append without
// clearing. Default is the single entry `"lib"`. Issue #413.
void module_set_lib_dir(const char* lib_dir);

// Append a single directory to the lib search path. Used by `ae run
// --lib a --lib b` to compose paths from repeated flags. Silently
// no-ops on NULL or empty input and on overflow past
// AETHER_LIB_DIRS_MAX. Issue #413.
void module_add_lib_dir(const char* dir);

// Append a separator-string of directories ("a:b:c" POSIX,
// "a;b;c" Windows) to the lib search path. Each segment is routed
// through `module_add_lib_dir` so normalisation, dedup, and the
// cap behave identically to repeated flags. Single source of truth
// for separator parsing — both `module_set_lib_dir` and aetherc's
// `--lib` handler call this. Issue #413.
void module_add_lib_dirs(const char* spec);

// #2699: replace each legacy `export <declaration>` at the top of the file
// being compiled with the declaration it wraps. The wrapper only tells an
// importer what it may name, which the module system reads from each
// module's own parse, so to the file itself an exported definition is one
// like any other, and every pass from here on sees it that way. `export
// name` is kept. Call after parse_program() and before module_orchestrate().
void module_unwrap_entry_exports(ASTNode* program);

// Orchestrate all module loading: scan imports, resolve, parse, cache, detect cycles.
// Returns 1 on success, 0 on circular dependency error.
int module_orchestrate(ASTNode* program);

// Parse a single module file into an AST. Saves/restores lexer state.
ASTNode* module_parse_file(const char* file_path);

/* #1746: parses the module at `source_path` and encodes it as a compiled
 * module artifact recording `source_rel` (its install-relative path, e.g.
 * std/cryptography/sm3/module.ae). Returns the malloc'd artifact bytes, or
 * NULL with *err set when the module does not parse cleanly. */
char* module_build_artifact(const char* source_path, const char* source_rel,
                            size_t* out_len, const char** err);

// --- Dependency recording (issue #1882, depfile cache key) --------------------
// The resolver records every path it PROBES (whether the file was there or not)
// and every file it PARSES, so `aetherc --emit-deps` can write an exact
// invalidation manifest. The cache key on a warm run hashes that manifest
// instead of walking whole directory trees. Recording the MISSES matters: a
// module dropped in at a path an earlier resolver `Try` probed-and-missed
// shadows the one that resolved, and only a recorded miss makes that
// insertion bust the cache (Nic's requirement — see
// docs/notes/import-closure-cache-key.md).
//
// Off by default; module_dep_recording_enable() turns it on for a build that
// asked for --emit-deps. module_probe() is the wrapper the resolver's access()
// checks go through: it records `path` (found or not) and returns 1 if present.
void module_dep_recording_enable(void);
int  module_probe(const char* path);            // access(F_OK)==0, and record
void module_dep_record_read(const char* path);  // a file whose CONTENTS matter
/* The same for a file aetherc compiles from `text`, which the manifest names
 * by its hash as well (aether_text_hash.h), so that ae can tell whether the
 * file still holds what was compiled (#4269). */
void module_dep_record_text(const char* path, const char* text, size_t len);
// Write the manifest: two sections, "read <path>" (content-hashed on reuse) and
// "absent <path>" (a newly-present file busts the cache). Returns 0 on success;
// otherwise no manifest is left at out_path, so the next build keys on the
// source tree rather than on a list that misses files.
int  module_dep_write(const char* out_path);

// #2125 `@source("lanes.c")`: the path of one directive, resolved against the
// directory of the .ae file it was written in (an absolute path is kept as
// written). Returns malloc'd memory; caller frees.
char* module_resolve_source_directive(ASTNode* directive);
// Every top-level @source of one AST: the file must exist (reported at the
// directive, since the C compiler's "No such file" would name neither the
// module nor the line) and is recorded as a `read` dependency, so a warm
// cached build is invalidated when the C changes. Returns 1 when all resolve.
int module_check_source_directives(ASTNode* ast);

// Resolve module name to file path. Returns malloc'd path or NULL. Caller frees.
char* module_resolve_stdlib_path(const char* module_name);  // "fs" -> path
char* module_resolve_contrib_path(const char* module_name); // "sqlite" -> path
char* module_resolve_local_path(const char* module_path);   // "mypackage.utils" -> path

// Merge pure Aether module functions into the main program AST.
// Call after module_orchestrate() and before typecheck_program().
void module_merge_into_program(ASTNode* program);

// Tree-shake the merged program AST: remove imported function and
// builder definitions that no user-reachable code transitively calls.
// Roots: main(), actor handlers, exports, and any non-imported user
// function/builder. Closure: every function-call target named anywhere
// in those roots' bodies, recursively through merged code.
//
// Two halves (#2613). module_mark_unreachable runs AFTER
// module_merge_into_program (so the closure can see merged helpers) and
// BEFORE typecheck_program, and only records what the program does not
// reach. module_sweep_unreachable runs AFTER typecheck_program and drops
// exactly those. So every function of every module in the build is
// type-checked, called or not, and the C output gcc compiles still holds
// only the slice of large stdlib modules the program uses.
// module_prune_unreachable is both at once, for callers with nothing to
// check in between.
void module_mark_unreachable(ASTNode* program);
void module_sweep_unreachable(ASTNode* program);
void module_prune_unreachable(ASTNode* program);

/* The compiler's argv[0], given by main() before anything changes
 * directory. Only OpenBSD reads it: it has no kernel query for a process's
 * own executable, which is how the stdlib beside an install is found. */
void module_set_argv0(const char* argv0);

#endif // AETHER_MODULE_H

