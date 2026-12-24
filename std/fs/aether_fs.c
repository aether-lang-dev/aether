#include "aether_fs.h"
#if defined(AETHER_NO_THREADING)
#include "../../runtime/actors/aether_panic.h"   /* aether_context_local: a cooperative build's per-task state */
#endif
#include "../../runtime/config/aether_optimization_config.h"
#include "../../runtime/utils/aether_compiler.h"
#include "../../runtime/aether_sandbox.h"
#include "../../runtime/aether_resource_caps.h"
#include "../../runtime/aether_closure_abi.h"
#include "../string/aether_string.h"
#include "../bytes/aether_bytes.h"   /* fs_pread_into_raw fills a caller's bytes buffer (#1102) */

#if !AETHER_HAS_FILESYSTEM
// Stubs when filesystem is unavailable (WASM, embedded)
File* file_open_raw(const char* p, const char* m) { (void)p; (void)m; return NULL; }
AetherString* file_read_all_raw(File* f) { (void)f; return NULL; }
int file_write_raw(File* f, const char* d, int l) { (void)f; (void)d; (void)l; return 0; }
int file_close_raw(File* f) { (void)f; return 0; }
int file_fd_raw(File* f) { (void)f; return -1; }
int file_exists(const char* p) { (void)p; return 0; }
int fs_path_exists(const char* p) { (void)p; return 0; }
int file_delete_raw(const char* p) { (void)p; return 0; }
int64_t file_size_raw(const char* p) { (void)p; return -1; }
int64_t file_mtime(const char* p) { (void)p; return 0; }
int dir_exists(const char* p) { (void)p; return 0; }
int dir_create_raw(const char* p) { (void)p; return 0; }
int dir_delete_raw(const char* p) { (void)p; return 0; }
int fs_mkdir_p_raw(const char* p) { (void)p; return 0; }
int fs_symlink_raw(const char* t, const char* l) { (void)t; (void)l; return 0; }
int fs_hard_link_raw(const char* t, const char* l) { (void)t; (void)l; return 0; }
char* fs_readlink_raw(const char* p) { (void)p; return NULL; }
char* fs_make_temp_dir_raw(const char* d, const char* p) { (void)d; (void)p; return NULL; }
char* fs_make_temp_file_raw(const char* d, const char* p) { (void)d; (void)p; return NULL; }
int fs_is_symlink(const char* p) { (void)p; return 0; }
int fs_is_socket(const char* p) { (void)p; return 0; }
int fs_write_binary_raw(const char* p, const char* d, int l) {
    (void)p; (void)d; (void)l; return 0;
}
int fs_write_atomic_raw(const char* p, const char* d, int l) {
    (void)p; (void)d; (void)l; return 0;
}
int fs_rename_raw(const char* f, const char* t) { (void)f; (void)t; return 0; }
int fs_stat_raw(const char* p, int* k, int64_t* s, int64_t* m) {
    (void)p;
    if (k) *k = 0; if (s) *s = 0; if (m) *m = 0;
    return 0;
}
int fs_try_stat(const char* p) { (void)p; return 0; }
int     fs_get_stat_kind(void)  { return 0; }
int64_t fs_get_stat_size(void)  { return 0; }
int64_t fs_get_stat_mtime(void) { return 0; }
int fs_try_statvfs(const char* p) { (void)p; return 0; }
int64_t fs_get_statvfs_total(void) { return 0; }
int64_t fs_get_statvfs_free(void)  { return 0; }
int64_t fs_get_statvfs_avail(void) { return 0; }
int fs_try_mounts(void) { return -1; }
int fs_get_mount_count(void) { return 0; }
const char* fs_get_mount_source(int i)  { (void)i; return ""; }
const char* fs_get_mount_point(int i)   { (void)i; return ""; }
const char* fs_get_mount_fstype(int i)  { (void)i; return ""; }
const char* fs_get_mount_options(int i) { (void)i; return ""; }
void fs_release_mounts(void) {}
int fs_try_block_info(const char* d) { (void)d; return 0; }
int64_t fs_get_block_size_bytes(void) { return 0; }
int fs_get_block_removable(void) { return -1; }
const char* fs_get_block_transport(void) { return ""; }
char* fs_read_binary_raw(const char* p, int* n) {
    (void)p; if (n) *n = 0; return NULL;
}
const char* fs_error_message(const char* path, const char* fallback) {
    (void)path;
    return (fallback && *fallback) ? fallback : "fs unavailable";
}
int fs_try_read_binary(const char* p) { (void)p; return 0; }
const char* fs_get_read_binary(void) { return NULL; }
int fs_get_read_binary_length(void) { return 0; }
void fs_release_read_binary(void) {}
typedef struct { void* _0; int _1; const char* _2; } _tuple_ptr_int_string;
_tuple_ptr_int_string fs_read_binary_tuple(const char* p) {
    (void)p; _tuple_ptr_int_string out = { NULL, 0, "fs unavailable" }; return out;
}
typedef struct { int _0; int _1; const char* _2; } _tuple_int_int_string;
_tuple_int_int_string fs_copy_raw(const char* s, const char* d) {
    (void)s; (void)d;
    _tuple_int_int_string out = { 0, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string fs_move_raw(const char* s, const char* d) {
    (void)s; (void)d;
    _tuple_int_int_string out = { 0, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string fs_chmod_raw(const char* p, int m) {
    (void)p; (void)m;
    _tuple_int_int_string out = { 0, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string fs_unlink_raw(const char* p) {
    (void)p;
    _tuple_int_int_string out = { 0, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string dir_create_mode_raw(const char* p, int m) {
    (void)p; (void)m;
    _tuple_int_int_string out = { 0, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
typedef struct { const char* _0; int _1; const char* _2; } _tuple_string_int_string;
_tuple_string_int_string fs_realpath_raw(const char* p) {
    (void)p;
    _tuple_string_int_string out = { (const char*)string_empty(), AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
/* The descriptor and full-stat calls: no filesystem in this build. */
typedef struct { int64_t _0; int _1; const char* _2; } _tuple_long_int_string;
static _tuple_int_int_string fs_unavail_iks(int value) {
    _tuple_int_int_string out = { value, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string fs_stat_fill_raw(const char* p, int f, void* o) {
    (void)p; (void)f;
    for (int i = 0; o && i < 48; i++) ((unsigned char*)o)[i] = 0;
    return fs_unavail_iks(0);
}
void* fs_stat_new_raw(void) { return calloc(1, 48); }
void fs_stat_free_raw(void* p) { free(p); }
_tuple_int_int_string fs_lock_open_raw(const char* p) { (void)p; return fs_unavail_iks(-1); }
_tuple_int_int_string fs_try_lock_raw(int fd, int e) { (void)fd; (void)e; return fs_unavail_iks(0); }
_tuple_int_int_string fs_unlock_raw(int fd) { (void)fd; return fs_unavail_iks(0); }
_tuple_int_int_string fs_create_exclusive_raw(const char* p, int m) { (void)p; (void)m; return fs_unavail_iks(-1); }
_tuple_int_int_string fs_fchmod_raw(int fd, int m) { (void)fd; (void)m; return fs_unavail_iks(0); }
_tuple_int_int_string fs_fd_fsync_raw(int fd) { (void)fd; return fs_unavail_iks(0); }
_tuple_int_int_string fs_fd_truncate_raw(int fd, int64_t l) { (void)fd; (void)l; return fs_unavail_iks(0); }
_tuple_long_int_string fs_fd_size_raw(int fd) {
    (void)fd; _tuple_long_int_string out = { -1, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" }; return out;
}
_tuple_int_int_string fs_fd_pwrite_raw(int fd, const char* d, int l, int64_t o) {
    (void)fd; (void)d; (void)l; (void)o; return fs_unavail_iks(0);
}
char* path_join(const char* a, const char* b) { (void)a; (void)b; return NULL; }
char* path_dirname(const char* p) { (void)p; return NULL; }
char* path_basename(const char* p) { (void)p; return NULL; }
char* path_extension(const char* p) { (void)p; return NULL; }
int path_is_absolute(const char* p) { (void)p; return 0; }
const char* path_separator(void) {
#ifdef _WIN32
    return "\\";
#else
    return "/";
#endif
}
const char* path_list_separator(void) {
#ifdef _WIN32
    return ";";
#else
    return ":";
#endif
}
char* path_clean(const char* p) { (void)p; return NULL; }
int path_is_within_base(const char* base, const char* target) { (void)base; (void)target; return 0; }
char* path_rel(const char* base, const char* target) { (void)base; (void)target; return NULL; }
int64_t fs_pwrite_raw(File* f, const char* d, int l, int64_t o) { (void)f; (void)d; (void)l; (void)o; return -1; }
int fs_pread_raw(File* f, int l, int64_t o) { (void)f; (void)l; (void)o; return 0; }
int fs_pread_into_raw(File* f, AetherBytes* b, int l, int64_t o) { (void)f; (void)b; (void)l; (void)o; return -1; }
const char* fs_get_pread(void) { return ""; }
int fs_get_pread_length(void) { return 0; }
void fs_release_pread(void) {}
const char* fs_ftruncate_raw(File* f, int64_t l) { (void)f; (void)l; return "fs unavailable"; }
const char* fs_fsync_raw(File* f) { (void)f; return "fs unavailable"; }
DirList* dir_list_raw(const char* p) { (void)p; return NULL; }
const char* dir_list_error(const char* p) { (void)p; return "cannot list directory: built without filesystem support"; }
int dir_list_count(DirList* l) { (void)l; return 0; }
const char* dir_list_get(DirList* l, int i) { (void)l; (void)i; return NULL; }
int dir_list_kind(DirList* l, int i) { (void)l; (void)i; return 0; }
void dir_list_free(DirList* l) { (void)l; }
DirList* fs_glob_raw(const char* p) { (void)p; return NULL; }
DirList* fs_glob_multi_raw(void* l) { (void)l; return NULL; }
int fs_walk_raw(const char* r, void* c) { (void)r; (void)c; return -1; }
void* fs_watch_open_raw(const char* p) { (void)p; return NULL; }
int fs_watch_wait(void* w, int t) { (void)w; (void)t; return -1; }
void fs_watch_close(void* w) { (void)w; }
_tuple_string_int_string fs_getxattr_raw(const char* p, const char* n) {
    (void)p; (void)n;
    _tuple_string_int_string out = { (const char*)string_empty(), AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" };
    return out;
}
_tuple_int_int_string fs_setxattr_raw(const char* p, const char* n, const char* v, int l) {
    (void)p; (void)n; (void)v; (void)l; return fs_unavail_iks(0);
}
_tuple_int_int_string fs_removexattr_raw(const char* p, const char* n) {
    (void)p; (void)n; return fs_unavail_iks(0);
}
_tuple_ptr_int_string fs_listxattr_raw(const char* p) {
    (void)p; _tuple_ptr_int_string out = { NULL, AETHER_FS_KIND_UNAVAILABLE, "fs unavailable" }; return out;
}
#else

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>            // open() / O_CREAT / O_EXCL / O_NOFOLLOW
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/statvfs.h>     // statvfs() for fs_try_statvfs (#1117)
#endif
#include <stddef.h>           // offsetof for the mount-table getters (#1118)
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <sys/param.h>
#include <sys/ucred.h>
#include <sys/mount.h>        // getmntinfo() for fs_try_mounts
#elif defined(__NetBSD__)
#include <sys/param.h>
#include <sys/mount.h>        // getmntinfo() over struct statvfs
#endif

#ifdef _WIN32
    #include <direct.h>
    #include <io.h>            // _open / _unlink for atomic-write + delete
    #include <process.h>       // _getpid (for fs_write_atomic_raw tmp path)
    #include <windows.h>
    #include <winioctl.h>      // FSCTL_GET_REPARSE_POINT for fs_readlink_raw
    #include <aclapi.h>        // SetNamedSecurityInfoW: owner-only files
    #include <sddl.h>          // ConvertSidToStringSidW and the SDDL parser
    #include "../../runtime/aether_win_path.h"   // long paths, #3850
    #ifdef _MSC_VER
        #pragma comment(lib, "advapi32.lib")
    #endif
    // A path past MAX_PATH goes to the wide call on its long form instead
    // (fs_win_mkdir and the rest, below; #3850).
    #define mkdir(path, mode) fs_win_mkdir(path)
    #define rmdir fs_win_rmdir
    #define stat _stat
    #define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
    // Windows stat result has no S_ISREG / S_ISLNK macros; emulate the
    // former from the mode bits. S_ISLNK stays undefined here because
    // the lstat branch in fs_stat_raw is guarded by #ifndef _WIN32.
    #ifndef S_ISREG
        #define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
    #endif
#else
    #include <dirent.h>
    #include <unistd.h>
    #if !defined(__wasi__)
        #include <sys/file.h>      // flock() for fs_try_lock_raw
    #endif
    /* Per-platform zero-copy primitives for fs.copy.
     * Linux  : sys/sendfile.h + SYS_copy_file_range via syscall (no
     *          _GNU_SOURCE needed; avoids the feature-test macro
     *          dance for the whole TU).
     * macOS  : <copyfile.h> for fcopyfile(COPYFILE_DATA) — APFS clone
     *          on same-volume copies, kernel-level block copy
     *          otherwise. Always works since macOS 10.12.
     * Other  : pure POSIX read/write fallback (BSDs, illumos, etc.).
     */
    #if defined(__linux__)
        #include <sys/sendfile.h>
        #include <sys/syscall.h>
    #elif defined(__APPLE__)
        #include <copyfile.h>
    #endif
    #include <limits.h>           // INT_MAX (saturate the byte count)
#endif

#if defined(_WIN32) && AETHER_HAS_FILESYSTEM
/* Owner-only files and directories on Windows.
 *
 * Windows keeps no POSIX mode bits: who may open a file is its DACL, which a
 * new file inherits from its folder (on a user's own profile that already
 * keeps other users out; under C:\ProgramData, C:\Users\Public or a shared
 * drive it does not). So a mode with no group or other bits -- 0600, 0700,
 * 0400 -- is made true by giving the object a *protected* DACL, one that
 * inherits nothing from its folder, with three entries: the current user,
 * SYSTEM and the Administrators group, each with full control. That is the
 * set OpenSSH for Windows accepts on a private key file, and the nearest
 * Windows has to POSIX's "the owner, and root": SYSTEM is the OS itself
 * (backup, indexing, antivirus), and an elevated administrator can take
 * ownership of any file whatever its DACL, so leaving Administrators out
 * would break administration while keeping nobody out. Another, ordinary
 * user's token matches none of the three and is refused.
 *
 * A directory's entries are inherited by what is created in it (OI)(CI),
 * so a file made in a 0700 directory is private from its first byte.
 *
 * The current user is the process token's user, not the file's recorded
 * owner: an administrator's new files are owned by the Administrators
 * group, and "only me" means the account running the program. */

/* UTF-8 -> UTF-16 as it is, cap-accounted like the realpath path scratch
 * (#462). `*bytes` is what to hand aether_caps_free. For what is not a path
 * a call opens by: a symbolic link's target, stored as given. */
static wchar_t* fs_win_utf16(const char* utf8, size_t* bytes) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0) return NULL;
    *bytes = (size_t)n * sizeof(wchar_t);
    wchar_t* w = (wchar_t*)aether_caps_malloc(*bytes);
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
    return w;
}

/* `w` (from fs_win_utf16, `*bytes` long) as a Win32 call is given it: past
 * MAX_PATH its long form (aether_win_path.h), in place of `w`, which is
 * freed; any other path is `w` itself, unchanged. NULL when the long form
 * cannot be made. */
static wchar_t* fs_win_lengthen(wchar_t* w, size_t* bytes) {
    if (!w || !aether_win_path_is_long(w)) return w;
    DWORD need = aether_win_long_form(w, NULL, 0);
    size_t lbytes = (size_t)need * sizeof(wchar_t);
    wchar_t* lw = need ? (wchar_t*)aether_caps_malloc(lbytes) : NULL;
    if (lw && !aether_win_long_form(w, lw, need)) {
        aether_caps_free(lw, lbytes);
        lw = NULL;
    }
    aether_caps_free(w, *bytes);
    if (lw) *bytes = lbytes;
    return lw;
}

/* A path as a Win32 call is given it (#3850): the one place std.fs turns a
 * UTF-8 path into the wide path of a call by name. A path under MAX_PATH is
 * converted as it is; one at or past it is made absolute, its separators
 * and "." and ".." resolved, and prefixed "\\?\" (aether_win_path.h), so
 * every call takes a long path as it takes a short one. */
static wchar_t* fs_win_wide(const char* utf8, size_t* bytes) {
    return fs_win_lengthen(fs_win_utf16(utf8, bytes), bytes);
}

/* For the narrow calls std.fs makes (the CRT's, FindFirstFileA): the long
 * form of `path` when it is at or past MAX_PATH, for the wide call to be
 * given instead; NULL for any other, which the narrow call takes as it
 * always has. */
static wchar_t* fs_win_long(const char* path, size_t* bytes) {
    /* UTF-16 never has more units than UTF-8 has bytes. */
    if (!path || strlen(path) + 1 < AETHER_WIN_LONG_PATH) return NULL;
    wchar_t* w = fs_win_utf16(path, bytes);
    if (!w) return NULL;
    if (!aether_win_path_is_long(w)) {
        aether_caps_free(w, *bytes);
        return NULL;
    }
    return fs_win_lengthen(w, bytes);
}

/* Free a long form, keeping the errno and last error its call left. */
static void fs_win_long_free(wchar_t* w, size_t bytes) {
    int e = errno;
    DWORD le = GetLastError();
    aether_caps_free(w, bytes);
    errno = e;
    SetLastError(le);
}

/* The narrow CRT calls std.fs makes by name, a path past MAX_PATH given to
 * the wide twin in its long form instead (#3850). */
static int fs_win_mkdir(const char* path) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _mkdir(path);
    int rc = _wmkdir(w);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_rmdir(const char* path) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _rmdir(path);
    int rc = _wrmdir(w);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_remove(const char* path) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return remove(path);
    int rc = _wremove(w);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_unlink(const char* path) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _unlink(path);
    int rc = _wunlink(w);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_open(const char* path, int flags, int mode) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _open(path, flags, mode);
    int rc = _wopen(w, flags, mode);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_stat(const char* path, struct _stat* st) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _stat(path, st);
    int rc = _wstat(w, st);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_stati64(const char* path, struct _stati64* st) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _stati64(path, st);
    int rc = _wstati64(w, st);
    fs_win_long_free(w, b);
    return rc;
}

static int fs_win_stat64(const char* path, struct _stat64* st) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return _stat64(path, st);
    int rc = _wstat64(w, st);
    fs_win_long_free(w, b);
    return rc;
}

static DWORD fs_win_attrs(const char* path) {
    size_t b = 0;
    wchar_t* w = fs_win_long(path, &b);
    if (!w) return GetFileAttributesA(path);
    DWORD a = GetFileAttributesW(w);
    fs_win_long_free(w, b);
    return a;
}

/* A found entry as FindFirstFileA gives it under the UTF-8 code page: its
 * name in UTF-8, the rest as found. 0 when the name does not fit. */
static int fs_win_find_data_a(const WIN32_FIND_DATAW* w, WIN32_FIND_DATAA* a) {
    memset(a, 0, sizeof *a);
    a->dwFileAttributes = w->dwFileAttributes;
    a->ftCreationTime = w->ftCreationTime;
    a->ftLastAccessTime = w->ftLastAccessTime;
    a->ftLastWriteTime = w->ftLastWriteTime;
    a->nFileSizeHigh = w->nFileSizeHigh;
    a->nFileSizeLow = w->nFileSizeLow;
    a->dwReserved0 = w->dwReserved0;
    a->dwReserved1 = w->dwReserved1;
    return WideCharToMultiByte(CP_UTF8, 0, w->cFileName, -1, a->cFileName, (int)sizeof a->cFileName,
                               NULL, NULL) > 0;
}

/* FindFirstFileA, and for a pattern past MAX_PATH FindFirstFileW on its long
 * form (#3850), its entries given as FindFirstFileA gives them. `*wide` says
 * which, for fs_win_find_next; FindClose closes either. */
static HANDLE fs_win_find_first(const char* pattern, WIN32_FIND_DATAA* fd, int* wide) {
    size_t b = 0;
    wchar_t* w = fs_win_long(pattern, &b);
    *wide = w != NULL;
    if (!w) return FindFirstFileA(pattern, fd);
    WIN32_FIND_DATAW wfd;
    HANDLE h = FindFirstFileW(w, &wfd);
    fs_win_long_free(w, b);
    if (h == INVALID_HANDLE_VALUE) return h;
    while (!fs_win_find_data_a(&wfd, fd)) {   /* a name too long for it: passed over */
        if (!FindNextFileW(h, &wfd)) {
            FindClose(h);
            SetLastError(ERROR_FILE_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
    }
    return h;
}

static BOOL fs_win_find_next(HANDLE h, WIN32_FIND_DATAA* fd, int wide) {
    if (!wide) return FindNextFileA(h, fd);
    WIN32_FIND_DATAW wfd;
    while (FindNextFileW(h, &wfd)) {
        if (fs_win_find_data_a(&wfd, fd)) return TRUE;
    }
    return FALSE;
}

/* The entries of the directory `dir`: fs_win_find_first of "<dir>\*", the
 * pattern not cut at MAX_PATH. */
static HANDLE fs_win_find_in(const char* dir, WIN32_FIND_DATAA* fd, int* wide) {
    size_t cap = strlen(dir) + 3;
    char small[MAX_PATH];
    char* pattern = cap <= sizeof small ? small : (char*)aether_caps_malloc(cap);
    *wide = 0;
    if (!pattern) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    snprintf(pattern, cap, "%s\\*", dir);
    HANDLE h = fs_win_find_first(pattern, fd, wide);
    if (pattern != small) {
        DWORD e = GetLastError();
        aether_caps_free(pattern, cap);
        SetLastError(e);
    }
    return h;
}

/* The SDDL for an owner-only object: "D:P" a protected DACL, then an
 * allow-full-control entry each for the user, SYSTEM and Administrators;
 * `inherit` adds (OI)(CI) for a directory. NULL when the process token's
 * user cannot be read. The caller LocalFree's the result. */
static wchar_t* fs_win_private_sddl(int inherit) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return NULL;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, NULL, 0, &need);
    TOKEN_USER* tu = need ? (TOKEN_USER*)LocalAlloc(LMEM_FIXED, need) : NULL;
    wchar_t* sid = NULL;
    if (tu && GetTokenInformation(tok, TokenUser, tu, need, &need)) {
        ConvertSidToStringSidW(tu->User.Sid, &sid);
    }
    if (tu) LocalFree(tu);
    CloseHandle(tok);
    if (!sid) return NULL;
    const wchar_t* fl = inherit ? L"OICI" : L"";
    size_t cap = wcslen(sid) + 96;
    wchar_t* sddl = (wchar_t*)LocalAlloc(LMEM_FIXED, cap * sizeof(wchar_t));
    if (sddl) {
        _snwprintf(sddl, cap, L"D:P(A;%ls;FA;;;%ls)(A;%ls;FA;;;SY)(A;%ls;FA;;;BA)",
                   fl, sid, fl, fl);
        sddl[cap - 1] = L'\0';
    }
    LocalFree(sid);
    return sddl;
}

/* A security descriptor for an owner-only object, for CreateDirectoryW or
 * SetNamedSecurityInfoW. NULL on failure, with GetLastError set. The caller
 * LocalFree's it. */
static PSECURITY_DESCRIPTOR fs_win_private_sd(int inherit) {
    wchar_t* sddl = fs_win_private_sddl(inherit);
    if (!sddl) return NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) {
        sd = NULL;
    }
    LocalFree(sddl);
    return sd;
}

/* Apply `mode`'s group/other intent to `wpath`. With no group or other bit
 * the object gets the owner-only DACL above. With any of them, a DACL this
 * call (or anyone) protected is unprotected again, so the object takes its
 * folder's inherited entries back, which is what 0644 after 0600 means; an
 * unprotected DACL is left as it is, so a chmod that only toggles the write
 * bit changes no one's access. Returns 0 (ERROR_SUCCESS) or a Win32 error. */
static DWORD fs_win_apply_mode_acl(const wchar_t* wpath, int mode, int is_dir) {
    if ((mode & 077) == 0) {
        PSECURITY_DESCRIPTOR sd = fs_win_private_sd(is_dir);
        if (!sd) return GetLastError() ? GetLastError() : ERROR_INVALID_SECURITY_DESCR;
        BOOL present = FALSE, defaulted = FALSE;
        PACL dacl = NULL;
        DWORD rc = ERROR_INVALID_SECURITY_DESCR;
        if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present) {
            rc = SetNamedSecurityInfoW((LPWSTR)wpath, SE_FILE_OBJECT,
                                       DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                       NULL, NULL, dacl, NULL);
        }
        LocalFree(sd);
        return rc;
    }
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD rc = GetNamedSecurityInfoW(wpath, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                     NULL, NULL, &dacl, NULL, &sd);
    if (rc != ERROR_SUCCESS) return rc;
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    if (GetSecurityDescriptorControl(sd, &ctl, &rev) && (ctl & SE_DACL_PROTECTED) && dacl) {
        /* Inherited entries in `dacl` are dropped and recomputed from the
         * folder; the explicit ones stay. */
        rc = SetNamedSecurityInfoW((LPWSTR)wpath, SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION,
                                   NULL, NULL, dacl, NULL);
    }
    LocalFree(sd);
    return rc;
}

/* fs_win_apply_mode_acl through `h`, a verified handle on the object, for
 * fs.chmod (#3751): the object the check saw is the one changed, whatever
 * its name leads to by now. `h` carries READ_CONTROL and WRITE_DAC where
 * they were had; a change that needs one it lacks fails ACCESS_DENIED, as
 * the same change by name did. */
static DWORD fs_win_apply_mode_acl_handle(HANDLE h, int mode, int is_dir) {
    if ((mode & 077) == 0) {
        PSECURITY_DESCRIPTOR sd = fs_win_private_sd(is_dir);
        if (!sd) return GetLastError() ? GetLastError() : ERROR_INVALID_SECURITY_DESCR;
        BOOL present = FALSE, defaulted = FALSE;
        PACL dacl = NULL;
        DWORD rc = ERROR_INVALID_SECURITY_DESCR;
        if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present) {
            rc = SetSecurityInfo(h, SE_FILE_OBJECT,
                                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                 NULL, NULL, dacl, NULL);
        }
        LocalFree(sd);
        return rc;
    }
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD rc = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd);
    if (rc != ERROR_SUCCESS) return rc;
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    if (GetSecurityDescriptorControl(sd, &ctl, &rev) && (ctl & SE_DACL_PROTECTED) && dacl) {
        /* Inherited entries in `dacl` are dropped and recomputed from the
         * folder; the explicit ones stay. */
        rc = SetSecurityInfo(h, SE_FILE_OBJECT,
                             DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION,
                             NULL, NULL, dacl, NULL);
    }
    LocalFree(sd);
    return rc;
}

/* 1 when `wpath`'s DACL is protected (inherits nothing from its folder),
 * which is what an owner-only mode leaves (fs_win_apply_mode_acl); 0 when
 * it is not, or cannot be read. */
static int fs_win_dacl_protected(const wchar_t* wpath) {
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetNamedSecurityInfoW(wpath, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                              NULL, NULL, &dacl, NULL, &sd) != ERROR_SUCCESS) {
        return 0;
    }
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    int prot = GetSecurityDescriptorControl(sd, &ctl, &rev) && (ctl & SE_DACL_PROTECTED);
    LocalFree(sd);
    return prot;
}

/* fs.copy's destination, before a byte of an owner-only source lands in it:
 * made owner-only the way chmod 0o600 makes a file. A new file is created
 * with that DACL (CREATE_NEW, in the one call, so it is never readable with
 * its folder's entries); an existing one gets it first. CopyFileExW then
 * writes into it and keeps the DACL the destination has (it gives a new file
 * its folder's). Returns 0 or a Win32 error; `*created` is 1 when this made
 * the file, for the caller to remove on a later failure. */
static DWORD fs_win_private_dest(const wchar_t* wdst, int* created) {
    *created = 0;
    PSECURITY_DESCRIPTOR sd = fs_win_private_sd(0);
    if (!sd) return GetLastError() ? GetLastError() : ERROR_INVALID_SECURITY_DESCR;
    SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };
    HANDLE h = CreateFileW(wdst, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD rc = ERROR_SUCCESS;
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        *created = 1;
    } else if (GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS) {
        rc = fs_win_apply_mode_acl(wdst, 0600, 0);
    } else {
        rc = GetLastError();
    }
    LocalFree(sd);
    return rc;
}
#endif

/* remove(3) by name; on Windows a path past MAX_PATH through _wremove on its
 * long form (fs_win_remove, #3850). */
#ifdef _WIN32
#define fs_remove_named(p) fs_win_remove(p)
#else
#define fs_remove_named(p) remove(p)
#endif

// The payload+length for write_binary / write_atomic. `data` is always raw
// bytes: std.fs passes a byte[] slice's data pointer through a `ptr`-typed
// extern (#2301). This used to sniff for an AetherString header and
// unwrap one, back when a string could arrive here un-unwrapped — but a
// sniff on raw bytes misreads any payload that happens to begin with the
// header magic (DE C0 57 AE) as a header and writes from the `data` pointer
// it then reads out of those bytes. With the payload always raw, the only
// correct reading is the literal one.
static inline const char* fs_unwrap_bytes(const char* data, int explicit_len, size_t* out_len) {
    if (!data || explicit_len <= 0) { *out_len = 0; return data; }
    *out_len = (size_t)explicit_len;
    return data;
}

// File operations
File* file_open_raw(const char* path, const char* mode) {
    if (!path || !mode) { errno = 0; return NULL; }

    /* Verbatim bytes on every platform. fs.read / fs.write / read_binary /
     * write_binary / std.io all open binary; this was the one entry point
     * that handed the caller's mode to fopen as written, so on Windows
     * `fs.open(p, "w")` was a TEXT stream: every '\n' the handle then took
     * through pwrite became "\r\n" on disk (6 bytes written, 8 in the
     * file), and a "r" handle folded "\r\n" back and stopped at 0x1A —
     * the positional family is documented binary-safe. 'b' is a no-op on
     * POSIX; a mode that already has it is passed through. */
    char bmode[8];
    if (!strchr(mode, 'b') && !strchr(mode, 't') && strlen(mode) < sizeof(bmode) - 1) {
        /* An explicit 't' is a caller asking for C's text mode and is
         * passed through (UCRT rejects a mode with both 't' and 'b'). */
        /* "w" -> "wb", "a+" -> "a+b", "r+" -> "r+b" (C11 7.21.5.3 allows the
         * 'b' after the '+'). */
        snprintf(bmode, sizeof(bmode), "%sb", mode);
        mode = bmode;
    }
    // The sandbox checks what the mode asks of the file: "r+" reads and
    // writes, so it needs fs_read and fs_write (#3742). The file opened is
    // the one checked (aether_sandbox_fopen, #3751). A refusal reads as
    // EACCES, as libaether_sandbox_preload's refusals do, so a caller that
    // renders errno says "Permission denied" rather than a stale reason.
    FILE* fp = (FILE*)aether_sandbox_fopen(path, mode);
    if (!fp) return NULL;

    File* file = (File*)aether_caps_malloc(sizeof(File));
    if (!file) { fclose(fp); return NULL; }
    file->handle = fp;
    file->is_open = 1;
    /* #462: cap-account the retained path copy — a sandboxed caller can
     * craft an enormous filename to inflate filesystem-driven memory.
     * Freed with the matching length in file_close_raw. */
    size_t plen = strlen(path) + 1;
    char* pcopy = (char*)aether_caps_malloc(plen);
    if (pcopy) memcpy(pcopy, path, plen);
    file->path = pcopy;
    return file;
}

/* Grow-and-read an open stream to EOF into a caller-owned AetherString.
 * Used as the fallback when the fast size-based path can't work: `/proc`
 * and `/sys` seq-files report size 0 from ftell, and pipes/sockets aren't
 * seekable at all, and the size-based path would silently return an empty
 * string. Returns NULL on OOM or a read error (#1116). Cap-aware via
 * aether_caps_realloc; the grown buffer becomes the string's payload. */
static AetherString* read_stream_to_eof(FILE* fp) {
    size_t cap = 65536;   /* one page-ish chunk; grows as needed */
    size_t len = 0;
    char* buffer = (char*)aether_caps_malloc(cap);
    if (!buffer) return NULL;
    for (;;) {
        if (len + 4096 > cap) {
            size_t new_cap = cap * 2;
            char* grown = (char*)aether_caps_realloc(buffer, cap, new_cap);
            if (!grown) { aether_caps_free(buffer, cap); return NULL; }
            buffer = grown;
            cap = new_cap;
        }
        size_t n = fread(buffer + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) break;   /* EOF or error; ferror check below */
    }
    if (ferror(fp)) { aether_caps_free(buffer, cap); return NULL; }
    buffer[len] = '\0';
    /* Adopt the buffer as the payload: `capacity` is what was allocated,
     * which is what string_release gives back. */
    return string_adopt_caps_buffer(buffer, len, cap);
}

/* A stream open on a directory. fopen(dir, "r") succeeds on every POSIX
 * libc; Linux then fails the read with EISDIR, but NetBSD's read(2) returns
 * the directory's raw entries, so fs.read("/tmp") succeeded with bytes in
 * it. Refused before any read, with EISDIR, on every platform. */
static int fs_stream_is_dir(FILE* fp) {
#ifdef _WIN32
    (void)fp;   /* fopen refuses a directory there */
    return 0;
#else
    struct stat st;
    int fd = fileno(fp);
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    errno = EISDIR;
    return 1;
#endif
}

/* The whole file as a refcounted AetherString carrying its byte count, so
 * fs.read returns every byte of a file with a NUL in it (#2469). It was a
 * bare `char*`, which the Aether side measured with strlen: a 5-byte
 * "ab\0cd" read back as "ab", with no error. */
AetherString* file_read_all_raw(File* file) {
    if (!file || !file->is_open) return NULL;

    FILE* fp = (FILE*)file->handle;
    if (fs_stream_is_dir(fp)) return NULL;

    /* Fast path for regular, seekable files: size the buffer from the file
     * length and read once. Fall through to the EOF loop when the file isn't
     * seekable (pipe/socket) or reports size 0 (any /proc or /sys seq-file) —
     * the old code returned an empty string with no error in those cases
     * (#1116, the /proc/self/mountinfo silent-truncation bug). */
    if (fseek(fp, 0, SEEK_END) == 0) {
        long size = ftell(fp);
        if (size > 0 && fseek(fp, 0, SEEK_SET) == 0) {
            /* Cap-aware (#343): file size is OS-supplied and unbounded.
             * One block for header and payload, read in place. */
            AetherString* out = string_alloc_inline((size_t)size);
            if (!out) return NULL;
            char* buffer = out->data;
            errno = 0;
            size_t read = fread(buffer, 1, (size_t)size, fp);
            /* Report a failed or short read instead of returning what we got.
             * The streaming path below has always had this ferror check; this
             * fast path did not, so any failure here surfaced as a successful
             * read of an EMPTY string. Reading a directory is the everyday
             * case: on Linux fopen("/tmp","r") succeeds and ftell reports a
             * positive size, so control lands here, fread fails with EISDIR,
             * and fs.read returned ("", "") — success, no content, no error.
             * Same silent-truncation class as #1116, which fixed only the
             * streaming branch. */
            if (read != (size_t)size) {
                if (!ferror(fp) && feof(fp)) {
                    /* Genuinely shorter than advertised — the file shrank
                     * between ftell and fread. Keep what we read rather than
                     * failing; NUL-terminate at the real length. */
                    buffer[read] = '\0';
                    out->length = read;
                    return out;
                }
                string_release(out);
                return NULL;
            }
            return out;
        }
        /* size <= 0 or re-seek failed: rewind (best-effort) and stream. */
        fseek(fp, 0, SEEK_SET);
    }
    return read_stream_to_eof(fp);
}

int file_write_raw(File* file, const char* data, int length) {
    if (!file || !file->is_open || !data) return 0;

    FILE* fp = (FILE*)file->handle;
    size_t written = fwrite(data, 1, (size_t)length, fp);
    return (written == (size_t)length) ? 1 : 0;
}

/* 1 on success, 0 for a null handle, -1 when the close's flush fails: a
 * write buffered until now is not on disk (a full disk, a lost network
 * mount), which fs.close reports (#3179). The handle is freed either way. */
int file_close_raw(File* file) {
    if (!file) return 0;

    int rc = 1;
    if (file->is_open) {
        if (fclose((FILE*)file->handle) != 0) rc = -1;
        file->is_open = 0;
    }

    if (file->path) aether_caps_free((void*)file->path, strlen(file->path) + 1);
    aether_caps_free(file, sizeof(File));
    return rc;
}

/* ===================================================================
 * #640 — Positional binary-safe I/O: pwrite, pread, ftruncate, fsync.
 *
 * The POSIX positional family — required for any out-of-order writer
 * (rsync-style reconstruction, sparse-file build, parallel chunk
 * downloads, block scatter-gather). Wraps fileno(fp) on the FILE*
 * inside our File wrapper.
 *
 * `pwrite` and `pread` loop on short transfers — POSIX permits
 * returning fewer bytes than requested. EINTR retry is required;
 * a syscall interrupted by a signal returns -1 with errno=EINTR
 * and must be re-tried, not failed.
 *
 * fflush(fp) before pread/pwrite: the FILE* may have buffered data
 * not yet flushed to the fd. Without the flush, a pread of recently-
 * written data via the same handle reads stale-from-fd content.
 * =================================================================== */

#include <errno.h>

/* Returns bytes written on success, -1 on error. Loops on short
 * writes. `offset` is a byte position from start-of-file.
 * int64_t (not C `long`) so the definition matches the prototype the
 * compiler emits for an Aether `long` extern on LLP64 (#1021). */
int64_t fs_pwrite_raw(File* file, const char* data, int length, int64_t offset) {
    if (!file || !file->is_open || !data || length < 0 || offset < 0) return -1;
    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    int fd = fileno(fp);
    if (fd < 0) return -1;
    size_t total = 0;
    while (total < (size_t)length) {
#ifdef _WIN32
        /* Windows has no pwrite — emulate with seek + write. NOT
         * thread-safe across handles (the seek changes the file
         * position for the whole handle); fine for the single-
         * threaded port-server case the issue addresses. _fseeki64
         * because plain fseek takes a 32-bit long on Windows. */
        if (_fseeki64(fp, offset + (int64_t)total, SEEK_SET) != 0) return -1;
        size_t w = fwrite(data + total, 1, (size_t)length - total, fp);
        if (w == 0) return -1;
        total += w;
#else
        ssize_t w = pwrite(fd, data + total, (size_t)length - total,
                           (off_t)(offset + (int64_t)total));
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) break;
        total += (size_t)w;
#endif
    }
    return (int64_t)total;
}

/* TLS slot for the pread split-accessor — mirrors fs_get_read_binary.
 * Per-thread so concurrent positional reads on different threads
 * don't clobber. Lifetime is until the next call on the same thread
 * or an explicit release. */
#if defined(AETHER_NO_THREADING)
/* A cooperative build: a block of the calling task's execution context
 * (aether_panic.h), not a thread-local on every task's stack. */
AETHER_CONTEXT_CAPS_BUFFER(g_pread)
#define g_pread_buf (g_pread_here()->buf)
#define g_pread_cap (g_pread_here()->cap)
#define g_pread_len (g_pread_here()->len)
#else
static __thread unsigned char* g_pread_buf = NULL;
static __thread size_t         g_pread_cap = 0;
static __thread int            g_pread_len = 0;
#endif

static void release_pread_locked(void) {
    if (g_pread_buf) aether_caps_free(g_pread_buf, g_pread_cap);
    g_pread_buf = NULL;
    g_pread_cap = 0;
    g_pread_len = 0;
}

void fs_release_pread(void) {
    release_pread_locked();
}

const char* fs_get_pread(void) {
    return g_pread_buf ? (const char*)g_pread_buf : "";
}

int fs_get_pread_length(void) {
    return g_pread_len;
}

/* Returns 1 on success (TLS slot has up-to-length bytes; partial
 * EOF reads are still success), 0 on failure. */
int fs_pread_raw(File* file, int length, int64_t offset) {
    release_pread_locked();
    if (!file || !file->is_open || length < 0 || offset < 0) return 0;
    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    int fd = fileno(fp);
    if (fd < 0) return 0;

    size_t alloc = length > 0 ? (size_t)length : 1;
    unsigned char* buf = (unsigned char*)aether_caps_malloc(alloc);
    if (!buf) return 0;

    size_t total = 0;
    while (total < (size_t)length) {
#ifdef _WIN32
        if (_fseeki64(fp, offset + (int64_t)total, SEEK_SET) != 0) {
            aether_caps_free(buf, alloc); return 0;
        }
        size_t r = fread(buf + total, 1, (size_t)length - total, fp);
        if (r == 0) break;  /* EOF or error — return what we have. */
        total += r;
#else
        ssize_t r = pread(fd, buf + total, (size_t)length - total,
                          (off_t)(offset + (int64_t)total));
        if (r < 0) {
            if (errno == EINTR) continue;
            aether_caps_free(buf, alloc); return 0;
        }
        if (r == 0) break;  /* EOF — short read is success per the issue's contract. */
        total += (size_t)r;
#endif
    }
    g_pread_buf = buf;
    g_pread_cap = alloc;
    g_pread_len = (int)total;
    return 1;
}

/* Zero-copy sibling of fs_pread_raw (#1102): read up to `length` bytes at
 * `offset` directly into the caller's `buf` storage, clamped to the
 * buffer's capacity, then publish the count as its logical length. A
 * fixed-size block reader can reuse one buffer across a loop instead of
 * allocating a fresh string per block. Returns the byte count (>= 0; 0 =
 * EOF, 0 < n < length = short read), or -1 on invalid args / I/O error;
 * on error the buffer is left empty. */
int fs_pread_into_raw(File* file, AetherBytes* buf, int length, int64_t offset) {
    if (!buf) return -1;
    if (!file || !file->is_open || length < 0 || offset < 0) {
        aether_bytes_set_length(buf, 0);
        return -1;
    }
    int cap = aether_bytes_capacity(buf);
    if (cap < 0) { return -1; }
    if (length > cap) length = cap;          /* clamp to buffer capacity */
    aether_bytes_set_length(buf, 0);         /* empty until success publishes the count */
    if (length == 0) return 0;

    unsigned char* dst = (unsigned char*)aether_bytes_data(buf);
    if (!dst) return -1;

    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    int fd = fileno(fp);
    if (fd < 0) return -1;

    size_t total = 0;
    while (total < (size_t)length) {
#ifdef _WIN32
        if (_fseeki64(fp, offset + (int64_t)total, SEEK_SET) != 0) return -1;
        size_t r = fread(dst + total, 1, (size_t)length - total, fp);
        if (r == 0) break;  /* EOF or error: return what we have (short read is success). */
        total += r;
#else
        ssize_t r = pread(fd, dst + total, (size_t)length - total,
                          (off_t)(offset + (int64_t)total));
        if (r < 0) {
            if (errno == EINTR) continue;
            aether_bytes_set_length(buf, 0);
            return -1;
        }
        if (r == 0) break;  /* EOF: short read is success per the contract. */
        total += (size_t)r;
#endif
    }
    aether_bytes_set_length(buf, (int)total);
    return (int)total;
}

/* ftruncate — set file length to `length` bytes. POSIX truncate(2)
 * extends with zero bytes when length > current size; SHOULD work
 * the same way on Windows via _chsize_s. Returns "" on success or
 * an error message. */
const char* fs_ftruncate_raw(File* file, int64_t length) {
    if (!file || !file->is_open || length < 0) return "invalid args";
    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    int fd = fileno(fp);
    if (fd < 0) return "no fd";
#ifdef _WIN32
    if (_chsize_s(fd, length) != 0) return "ftruncate failed";
#else
    if (ftruncate(fd, (off_t)length) != 0) return "ftruncate failed";
#endif
    return "";
}

#ifndef _WIN32
/* Flush `fd` to the device, which is what every durable call here means by
 * a sync: fs.fsync, fs.fd_fsync and write_atomic's staged file. On macOS
 * fsync(2) hands the data to the drive and returns while it may still sit
 * in the drive's own write cache, which a power loss drops; fcntl(F_FULLFSYNC)
 * asks the drive to flush that cache too, and is what macOS documents for
 * durability. A filesystem that does not take it (some network and FUSE
 * ones) refuses it, and fsync(2) is then the best there is. Elsewhere
 * fsync(2). Retried on EINTR. 0, or -1 with errno set. */
static int aether_fs_sync_fd(int fd) {
#ifdef F_FULLFSYNC
    for (;;) {
        if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
        if (errno != EINTR) break;
    }
    if (errno == EBADF || errno == EIO) return -1;
#endif
    while (fsync(fd) != 0) {
        if (errno != EINTR) return -1;
    }
    return 0;
}
#endif

/* fsync — flush to the device (aether_fs_sync_fd: F_FULLFSYNC on macOS).
 * Required after pwrite for durability guarantees. Windows _commit. */
/* Expose the OS-level descriptor inside an open File (issue #1003).
 * Exists so capability plumbing — capsicum.rights_limit() /
 * fcntls_limit() before capsicum.enter() — can narrow a descriptor the
 * program opened through the stdlib rather than a raw extern. The fd
 * is owned by the handle: callers must not close() it, and it dies
 * with file_close_raw() — which also frees the File itself, so this must
 * never be called on a closed handle (only on null, which returns -1).
 * fflush first so the fd's view matches the FILE*'s buffered state. */
int file_fd_raw(File* file) {
    if (!file || !file->is_open) return -1;
    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    return fileno(fp);
}

const char* fs_fsync_raw(File* file) {
    if (!file || !file->is_open) return "invalid args";
    FILE* fp = (FILE*)file->handle;
    fflush(fp);
    int fd = fileno(fp);
    if (fd < 0) return "no fd";
#ifdef _WIN32
    if (_commit(fd) != 0) return "fsync failed";
#else
    if (aether_fs_sync_fd(fd) != 0) return "fsync failed";
#endif
    return "";
}

/* A lookup inside an enforce block (#3751): fs_read on what `path` names,
 * and the lookup made from the anchor of its directory without following
 * its last name (POSIX), or through a handle opened and verified (Windows),
 * so a swap between the check and the lookup is not followed. 1 with `st`
 * filled, -1 refused or nothing there, 0 with no level in force: the caller
 * then makes its own. */
static int fs_sbx_lookup(const char* path, int nofollow, AetherSandboxStat* st) {
    if (aether_sandbox_levels_here() <= 0) return 0;
    return aether_sandbox_stat(path, nofollow, st) == 0 ? 1 : -1;
}

/* stat(2) by name; on Windows a path past MAX_PATH through _wstat on its long
 * form (fs_win_stat, #3850). */
#ifdef _WIN32
#define fs_stat_named(p, st) fs_win_stat((p), (st))
#else
#define fs_stat_named(p, st) stat((p), (st))
#endif

/* The POSIX lookups that do not follow a last symlink (lstat); Windows has
 * none and follows. */
#ifdef _WIN32
#define FS_NOFOLLOW_POSIX 0
#else
#define FS_NOFOLLOW_POSIX 1
#endif

int file_exists(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r) return r > 0 && ls.kind != AETHER_SANDBOX_KIND_DIR;
    }
    if (!aether_sandbox_check("fs_read", path)) return 0;

    struct stat st;
    return (fs_stat_named(path, &st) == 0 && !S_ISDIR(st.st_mode));
}

/* Path-agnostic existence check: returns 1 if anything is at `path`
 * (regular file, directory, symlink, fifo, socket, …), 0 otherwise.
 * Distinct from `file_exists` (which is regular-file-only) and
 * `dir_exists` (directory-only) — those are the type-specific
 * predicates. Use `fs_path_exists` when the caller doesn't care
 * what kind of thing is there, only whether the path is bound.
 *
 * Uses lstat so a dangling symlink reports as existing — matches
 * POSIX `test -e` and the conventional "is this path bound?"
 * shell idiom. Empty / NULL path returns 0. */
int fs_path_exists(const char* path) {
    if (!path || !*path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, FS_NOFOLLOW_POSIX, &ls);
        if (r) return r > 0;
    }
    // lstat looks at a symlink itself: its name is checked (#3751).
    if (!aether_sandbox_check_entry("fs_read", path)) return 0;

#ifdef _WIN32
    /* Windows lacks lstat; stat is fine — symlinks behave like
     * their target on Windows by default. */
    struct stat st;
    return fs_win_stat(path, &st) == 0 ? 1 : 0;
#else
    struct stat st;
    return lstat(path, &st) == 0 ? 1 : 0;
#endif
}

int file_delete_raw(const char* path) {
    if (!path) return 0;
    // remove() takes a symlink away, not what it leads to: its name is
    // checked, and on POSIX removed as checked (#3751).
#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) return aether_sandbox_remove(path) == 0 ? 1 : 0;
    if (!aether_sandbox_check_entry("fs_write", path)) return 0;
    return fs_win_remove(path) == 0 ? 1 : 0;
#else
    return aether_sandbox_remove(path) == 0 ? 1 : 0;
#endif
}

/* 64-bit stat shim (#1021). The size/mtime surfaces below return
 * int64_t — the C spelling of an Aether `long` extern (LLP64-safe;
 * plain C `long` is 32-bit on Windows). On POSIX, stat/lstat already
 * fill a 64-bit off_t/time_t on every platform we build. On Windows
 * the CRT's plain _stat carries a 32-bit st_size, so files >= 2 GiB
 * wrap — _stati64 is the 64-bit-size spelling. (No lstat on the
 * Windows CRT; fs_stat_raw's symlink branch is POSIX-only anyway.) */
#ifdef _WIN32
typedef struct _stati64 aether_stat64_t;
#define aether_stat64(p, st)  fs_win_stati64((p), (st))
#define aether_lstat64(p, st) fs_win_stati64((p), (st))
#else
typedef struct stat aether_stat64_t;
#define aether_stat64(p, st)  stat((p), (st))
#define aether_lstat64(p, st) lstat((p), (st))
#endif

int64_t file_size_raw(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r > 0) return (int64_t)ls.size;
        if (r < 0) return aether_sandbox_refused() ? 0 : -1;
    }
    if (!aether_sandbox_check("fs_read", path)) return 0;

    aether_stat64_t st;
    if (aether_stat64(path, &st) != 0) return -1;
    return (int64_t)st.st_size;
}

int64_t file_mtime(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r) return r > 0 ? (int64_t)ls.mtime : 0;
    }
    if (!aether_sandbox_check("fs_read", path)) return 0;   /* #3743 */

    aether_stat64_t st;
    if (aether_stat64(path, &st) != 0) return 0;
    return (int64_t)st.st_mtime;
}

// Like file_mtime but distinguishes "stat failed" (returns -1) from
// "file's mtime happens to be 0" (returns 0 — the Unix epoch). The
// older `file_mtime` collapses both into 0, swallowing the error.
// Aether-side callers should prefer `fs.mtime` (Go-style result tuple).
int64_t file_mtime_raw(const char* path) {
    if (!path) return -1;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r) return r > 0 ? (int64_t)ls.mtime : -1;
    }
    if (!aether_sandbox_check("fs_read", path)) return -1;   /* #3743 */

    aether_stat64_t st;
    if (aether_stat64(path, &st) != 0) return -1;
    return (int64_t)st.st_mtime;
}

/* A hard link is a second name for the target's contents: whatever may be
 * done through `link_path` can then be done to the target, so the target is
 * checked for both reading and writing, and the new name for writing. (A
 * symbolic link needs no check on its target: every later use of the link
 * is checked where it leads.) */
static int fs_hard_link_allowed(const char* target, const char* link_path) {
    return aether_sandbox_check("fs_write", link_path) &&
           aether_sandbox_check("fs_read", target) &&
           aether_sandbox_check("fs_write", target);
}

// Directory operations
int dir_exists(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r) return r > 0 && ls.kind == AETHER_SANDBOX_KIND_DIR;
    }
    if (!aether_sandbox_check("fs_read", path)) return 0;   /* as file_exists, #3743 */

    struct stat st;
    return (fs_stat_named(path, &st) == 0 && S_ISDIR(st.st_mode));
}

int dir_create_raw(const char* path) {
    if (!path) return 0;
    /* fs_write on the new name, as fs_mkdir_p_raw (#3743), made as checked
     * on POSIX (#3751). */
#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) return aether_sandbox_mkdir(path, 0755) == 0 ? 1 : 0;
    if (!aether_sandbox_check_entry("fs_write", path)) return 0;
    return mkdir(path, 0755) == 0 ? 1 : 0;
#else
    return aether_sandbox_mkdir(path, 0755) == 0 ? 1 : 0;
#endif
}

// Like dir_create_raw, but with an explicit mode. Lets users create
// private directories (e.g. 0700 for keys) atomically — without the
// mkdir-then-chmod race window the previous "always 0755 + shell out
// to chmod" workaround opened. Mode is masked with 0777 to keep
// callers from accidentally setting bits the kernel would reinterpret.
// Windows has no POSIX permission bits; there a mode with no group or
// other bit (0700) creates the directory with the owner-only DACL
// fs_chmod_raw describes, in the same CreateDirectoryW call, so it is
// never visible with its folder's broader entries. Any other mode is
// a plain mkdir that inherits its folder's.
static int aether_fs_errno_to_kind(int err);
#ifdef _WIN32
static int aether_fs_win_kind(DWORD err);
#endif

/* The OS step of dir_create_mode_raw (below, with the other kind-reporting
 * primitives): AETHER_FS_KIND_OK, or the kind of the failure. */
static int dir_create_mode_os(const char* path, int mode) {
#ifdef _WIN32
    size_t wbytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wbytes);
    if (!wpath) return AETHER_FS_KIND_INVALID;
    PSECURITY_DESCRIPTOR sd = NULL;
    if ((mode & 077) == 0) {
        sd = fs_win_private_sd(1);
        if (!sd) {
            aether_caps_free(wpath, wbytes);
            return aether_fs_win_kind(ERROR_INVALID_SECURITY_DESCR);
        }
    }
    SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };
    BOOL ok;
    if (aether_sandbox_levels_here() > 0) {
        /* Made by NtCreateFile relative to its directory, opened and
         * verified (#3751). */
        ok = aether_sandbox_win_mkdir(path, sd) == 0;
    } else {
        ok = CreateDirectoryW(wpath, sd ? &sa : NULL);
    }
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (sd) LocalFree(sd);
    aether_caps_free(wpath, wbytes);
    return aether_fs_win_kind(err);
#else
    return aether_sandbox_mkdir(path, mode & 0777) == 0 ? aether_fs_errno_to_kind(0)
                                                   : aether_fs_errno_to_kind(errno);
#endif
}

int dir_delete_raw(const char* path) {
    if (!path) return 0;
    /* #3743; the name itself, removed as checked on POSIX (#3751). */
#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) return aether_sandbox_rmdir(path) == 0 ? 1 : 0;
    if (!aether_sandbox_check_entry("fs_write", path)) return 0;
    return rmdir(path) == 0 ? 1 : 0;
#else
    return aether_sandbox_rmdir(path) == 0 ? 1 : 0;
#endif
}

// `mkdir -p` semantics: walk through each '/' in `path`, creating each
// intermediate directory if it doesn't already exist. Treats EEXIST as
// success at every step. Returns 1 on success, 0 on failure (e.g. path
// too long, or one of the components exists but isn't a directory).
//
// Windows note: a Windows-shaped path like `C:/msys64/tmp/foo` is
// passed in by cygpath-m'd MSYS scripts and by anything that builds
// paths from getenv-returned Windows roots. We skip the `C:` drive
// prefix before walking '/' separators so the loop never attempts
// `mkdir("C:")` (which fails — the trailing-backslash form `C:\`
// is the only valid shape, and that's already an existing root).
#if defined(AETHER_HAS_SANDBOX)
/* Each directory mkdir_p would make, parents and the path itself, is a write
 * of its own (#3769): checked, and audited, before anything is made. A
 * parent that is already a directory is walked through. 1 when every one
 * is allowed. */
static int fs_mkdir_p_allowed(const char* path) {
    char buf[4096];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) return 0;
    memcpy(buf, path, len + 1);
    size_t start = 1;
    if (len >= 2 && ((buf[0] >= 'A' && buf[0] <= 'Z') || (buf[0] >= 'a' && buf[0] <= 'z')) &&
        buf[1] == ':')
        start = (len >= 3 && (buf[2] == '/' || buf[2] == '\\')) ? 3 : 2;
    for (size_t i = start; i <= len; i++) {
        if (i < len && buf[i] != '/' && buf[i] != '\\') continue;
        char saved = buf[i];
        buf[i] = '\0';
        struct stat st;
        if (buf[0] && (fs_stat_named(buf, &st) != 0 || !S_ISDIR(st.st_mode)) &&
            !aether_sandbox_check("fs_write", buf))
            return 0;
        buf[i] = saved;
    }
    return 1;
}
#endif

int fs_mkdir_p_raw(const char* path) {
    if (!path || !*path) return 0;
#if defined(AETHER_HAS_SANDBOX)
    /* Inside an enforce block each directory it would make is checked
     * first (#3769), and then each is made from the one before it, none
     * followed (#3751). */
    if (aether_sandbox_levels_here() > 0) {
        if (!fs_mkdir_p_allowed(path)) { errno = EACCES; return 0; }
        return aether_sandbox_mkdir_p(path, 0755) == 0 ? 1 : 0;
    }
#endif
    if (!aether_sandbox_check("fs_write", path)) return 0;

    char buf[4096];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) return 0;
    memcpy(buf, path, len + 1);

    // Skip a Windows drive prefix (`X:`). Anything shaped
    // `<letter><colon>` at the start is a drive root that's already
    // present; we begin walking '/' from after it.
    size_t start = 1;
    if (len >= 2 &&
        ((buf[0] >= 'A' && buf[0] <= 'Z') || (buf[0] >= 'a' && buf[0] <= 'z')) &&
        buf[1] == ':') {
        // If a separator follows the colon (`C:/foo` or `C:\foo`),
        // skip past it too — the drive root itself doesn't need
        // creating, only the components beneath.
        start = (len >= 3 && (buf[2] == '/' || buf[2] == '\\')) ? 3 : 2;
    }

    // Step through each separator in the interior of the path,
    // creating each prefix as we go. Both '/' and '\' are honoured
    // as separators so paths from cygpath / Windows callers and
    // POSIX paths walk uniformly.
    for (size_t i = start; i < len; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            char saved = buf[i];
            buf[i] = '\0';
            // A parent that is already a directory is walked through; one
            // that has to be made is a write of its own, checked as one:
            // the check on `path` above covers only the last component.
            struct stat st;
            if (fs_stat_named(buf, &st) == 0) {
                if (!S_ISDIR(st.st_mode)) return 0;
            } else {
                if (!aether_sandbox_check("fs_write", buf)) { errno = EACCES; return 0; }
                if (mkdir(buf, 0755) != 0) {
                    // Tolerate already-exists. Anything else is a real failure.
                    if (errno != EEXIST) return 0;
                    if (fs_stat_named(buf, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
                }
            }
            buf[i] = saved;
        }
    }
    // Final component (if not already covered by a trailing slash)
    if (mkdir(buf, 0755) != 0) {
        if (errno != EEXIST) return 0;
        struct stat st;
        if (fs_stat_named(buf, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    }
    return 1;
}

/* fs.make_temp_file and fs.make_temp_dir inside an enforce block: the name
 * is made in the directory that was checked (aether_sandbox_temp_in, #3751).
 * 1 when that was the way (*out the new path, or NULL when refused or
 * failed), 0 when the caller makes it its own way. */
static int fs_temp_checked(const char* dir, const char* prefix, int is_dir, char** out) {
    char made[4096];
    int r = aether_sandbox_temp_in(dir, prefix, is_dir, made, sizeof made);
    if (r == -2) return 0;
    *out = r == 0 ? (char*)string_new_with_length(made, strlen(made)) : NULL;
    return 1;
}

#ifndef _WIN32

// Create a symbolic link at `link_path` pointing to `target`. The target
// is recorded verbatim — relative targets stay relative.
int fs_symlink_raw(const char* target, const char* link_path) {
    if (!target || !link_path) return 0;
    // The new name is checked and made as checked (#3751).
    return aether_sandbox_symlink(target, link_path) == 0 ? 1 : 0;
}

// Create a hard link: a second directory entry for the same file. Both
// names must be on one filesystem; directories cannot be hard-linked.
int fs_hard_link_raw(const char* target, const char* link_path) {
    if (!target || !link_path) return 0;
    // The new name needs fs_write, and may not reach the file more than the
    // old one may (aether_sandbox_link, #3751).
    return aether_sandbox_link(target, link_path) == 0 ? 1 : 0;
}

// Read a symbolic link. Returns the target as a counted string the caller
// owns, or NULL if `path` isn't a symlink or can't be read.
char* fs_readlink_raw(const char* path) {
    if (!path) return NULL;
    /* The link itself: fs_read on its name, and read from the anchor of its
     * directory inside an enforce block (#3751). */
    char buf[4096];
    ssize_t n = (ssize_t)aether_sandbox_readlink(path, buf, sizeof(buf) - 1);
    if (n < 0) return NULL;
    return (char*)string_new_with_length(buf, (size_t)n);
}

/* Create a uniquely-named temp DIRECTORY under `dir` whose name starts with
 * `prefix`, atomically (mkdtemp — no TOCTOU race). Returns the created path
 * (a counted string the caller owns) or NULL on failure. */
char* fs_make_temp_dir_raw(const char* dir, const char* prefix) {
    errno = 0; /* fs.make_temp_*'s error reads errno: only this call's (#3817) */
    if (!dir) dir = "/tmp";
    if (!prefix) prefix = "ae";
    char* made_out = NULL;
    if (fs_temp_checked(dir, prefix, 1, &made_out)) return made_out;
    if (!aether_sandbox_check("fs_write", dir)) return NULL;
#if defined(__wasi__)
    /* wasi-libc does not declare mkdtemp; the WASI filesystem is
     * capability-scoped and a fresh temp dir under an arbitrary path is not a
     * well-defined operation there. Report failure, which the .ae wrapper
     * turns into a "cannot create temp dir" error. */
    (void)dir; (void)prefix;
    return NULL;
#else
    char tmpl[4096];
    int w = snprintf(tmpl, sizeof(tmpl), "%s/%sXXXXXX", dir, prefix);
    if (w <= 0 || (size_t)w >= sizeof(tmpl)) return NULL;
    if (mkdtemp(tmpl) == NULL) return NULL;
    return (char*)string_new_with_length(tmpl, (size_t)w);
#endif
}

/* Create a uniquely-named temp FILE under `dir` whose name starts with
 * `prefix`, atomically (mkstemp — creates + opens O_EXCL, no race). Returns
 * the created path (a counted string the caller owns) or NULL on failure.
 * The fd is closed here — the caller writes via the returned path, matching
 * mktemp(1). */
char* fs_make_temp_file_raw(const char* dir, const char* prefix) {
    errno = 0; /* fs.make_temp_*'s error reads errno: only this call's (#3817) */
    if (!dir) dir = "/tmp";
    if (!prefix) prefix = "ae";
    char* made_out = NULL;
    if (fs_temp_checked(dir, prefix, 0, &made_out)) return made_out;
    if (!aether_sandbox_check("fs_write", dir)) return NULL;
#if defined(__wasi__)
    /* wasi-libc does not declare mkstemp; see fs_make_temp_dir_raw. */
    (void)dir; (void)prefix;
    return NULL;
#else
    char tmpl[4096];
    int w = snprintf(tmpl, sizeof(tmpl), "%s/%sXXXXXX", dir, prefix);
    if (w <= 0 || (size_t)w >= sizeof(tmpl)) return NULL;
    int fd = mkstemp(tmpl);
    if (fd < 0) return NULL;
    close(fd);
    return (char*)string_new_with_length(tmpl, (size_t)w);
#endif
}

// Returns 1 if `path` is a symlink (does NOT follow the link to check
// the target). Returns 0 otherwise — including when the path doesn't
// exist.
int fs_is_symlink(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 1, &ls);
        if (r) return r > 0 && ls.kind == AETHER_SANDBOX_KIND_SYMLINK;
    }
    if (!aether_sandbox_check_entry("fs_read", path)) return 0;   /* the link itself, #3751 */

    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    return S_ISLNK(st.st_mode) ? 1 : 0;
}

// #1368: Returns 1 if `path` is a UNIX-domain socket, else 0 (including when
// the path is missing). Follows symlinks (uses stat, not lstat) — the caller
// asking "is this a socket?" (e.g. a podman/docker socket auto-detect) cares
// about the target. Mirrors fs_is_symlink's shape. POSIX only; the Windows
// stub returns 0.
int fs_is_socket(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 0, &ls);
        if (r) return r > 0 && S_ISSOCK((mode_t)ls.mode);
    }
    if (!aether_sandbox_check("fs_read", path)) return 0;

    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISSOCK(st.st_mode) ? 1 : 0;
}

// The OS step of fs_unlink_raw (below): remove a file or symlink, never a
// directory. AETHER_FS_KIND_OK, or the kind of the failure. A directory is
// KIND_IS_DIR on every platform: Linux says EISDIR, but macOS and the BSDs
// say EPERM, which would otherwise read as a permission problem.
static int fs_unlink_os(const char* path) {
    if (aether_sandbox_unlink(path) == 0) return aether_fs_errno_to_kind(0);
    int err = errno;
    struct stat st;
    if ((err == EPERM || err == EACCES || err == EISDIR) &&
        lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        aether_fs_errno_to_kind(err);   /* fs.last_os_error() keeps the real code */
        return AETHER_FS_KIND_IS_DIR;
    }
    return aether_fs_errno_to_kind(err);
}

#else // _WIN32

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

/* The symlink half of REPARSE_DATA_BUFFER (ntifs.h — a driver-kit header
 * the SDK does not ship, so the layout is spelled here as Go, Python and
 * Rust do). PathBuffer holds the print name and the substitute name as
 * UTF-16 at the given byte offsets. */
typedef struct {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    ULONG  Flags;
    WCHAR  PathBuffer[1];
} fs_win_symlink_reparse;

/* A hard link on Windows: CreateHardLinkW (NTFS; same volume; files only). */
int fs_hard_link_raw(const char* target, const char* link_path) {
    if (!target || !link_path) return 0;
    // The new name needs fs_write, and may not reach the file more than the
    // old one may (#3751).
    if (aether_sandbox_levels_here() > 0) return aether_sandbox_link(target, link_path) == 0 ? 1 : 0;
    if (!aether_sandbox_check_link(target, link_path)) return 0;
    size_t wt_bytes = 0, wl_bytes = 0;
    wchar_t* wt = fs_win_wide(target, &wt_bytes);
    wchar_t* wl = fs_win_wide(link_path, &wl_bytes);
    int ok = 0;
    if (wt && wl) ok = CreateHardLinkW(wl, wt, NULL) ? 1 : 0;
    if (wt) aether_caps_free(wt, wt_bytes);
    if (wl) aether_caps_free(wl, wl_bytes);
    return ok;
}

/* Create a symbolic link at `link_path` pointing to `target`, the way the
 * POSIX twin does. Windows needs to know whether the link is to a
 * directory, so a target that resolves (relative to the link's own
 * directory, which is what a relative target means) to one is flagged as
 * such; a target that does not exist yet becomes a file link. Separators
 * in the target are stored as backslashes, since that is the only form
 * the object manager resolves; the link is otherwise verbatim. Creating a
 * link is a privilege on Windows: administrators have it, and since
 * Windows 10 1703 Developer Mode grants it to everyone through
 * SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE, which an older kernel
 * rejects as an invalid parameter, in which case the call is repeated
 * without it. */
int fs_symlink_raw(const char* target, const char* link_path) {
    if (!target || !link_path) return 0;
    if (!aether_sandbox_check_entry("fs_write", link_path)) return 0;   /* the new name, #3751 */
    size_t wt_bytes = 0, wl_bytes = 0, wn_bytes = 0;
    /* The target is stored as given; the link's name is a path a call
     * makes, past MAX_PATH in its long form (#3850). The probe is built
     * from the name as given, a relative target's ".." resolved with it. */
    wchar_t* wt = fs_win_utf16(target, &wt_bytes);
    wchar_t* wl = fs_win_wide(link_path, &wl_bytes);
    wchar_t* wn = fs_win_utf16(link_path, &wn_bytes);
    int ok = 0;
    if (wt && wl && wn) {
        for (wchar_t* c = wt; *c; c++) if (*c == L'/') *c = L'\\';
        DWORD flags = 0;
        int absolute = (wt[0] == L'\\') || (wt[0] && wt[1] == L':');
        size_t link_len = wcslen(wn), target_len = wcslen(wt);
        size_t probe_bytes = (link_len + target_len + 2) * sizeof(wchar_t);
        wchar_t* probe = (wchar_t*)aether_caps_malloc(probe_bytes);
        if (probe) {
            if (absolute) {
                wcscpy(probe, wt);
            } else {
                wchar_t* slash = NULL;
                for (wchar_t* c = wn; *c; c++) if (*c == L'\\' || *c == L'/') slash = c;
                size_t dir_len = slash ? (size_t)(slash - wn) + 1 : 0;
                memcpy(probe, wn, dir_len * sizeof(wchar_t));
                wcscpy(probe + dir_len, wt);
            }
            probe = fs_win_lengthen(probe, &probe_bytes);
        }
        if (probe) {
            DWORD attrs = GetFileAttributesW(probe);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
            }
            aether_caps_free(probe, probe_bytes);
        }
        ok = CreateSymbolicLinkW(wl, wt, flags | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
        if (!ok && GetLastError() == ERROR_INVALID_PARAMETER) {
            ok = CreateSymbolicLinkW(wl, wt, flags) != 0;
        }
        /* The link the OS made must be one the OS reports: readlink, is_symlink
         * and the directory-listing kinds all read the reparse tag, and a
         * "symlink" without one is not a symlink under this contract. Windows
         * always passes this; an emulation that answers CreateSymbolicLinkW
         * with something else (Wine's, which makes a Unix link and shows no
         * reparse point) is taken back down and reported as unsupported, the
         * same failure a missing privilege gives. */
        if (ok && !fs_is_symlink(link_path)) {
            if (flags & SYMBOLIC_LINK_FLAG_DIRECTORY) RemoveDirectoryW(wl); else DeleteFileW(wl);
            ok = 0;
        }
        /* CreateSymbolicLinkW has no handle form: inside an enforce block the
         * new link is opened (not followed) and its final path verified, and
         * one a junction swapped in sent elsewhere is removed again (#3751). */
        if (ok && aether_sandbox_win_verify_entry(link_path) != 0) ok = 0;
    }
    if (wt) aether_caps_free(wt, wt_bytes);
    if (wl) aether_caps_free(wl, wl_bytes);
    if (wn) aether_caps_free(wn, wn_bytes);
    return ok;
}

/* Read a symbolic link's target as stored, through the reparse point
 * itself (FILE_FLAG_OPEN_REPARSE_POINT, so the link is opened and not
 * what it points at). The print name is the target as it was given;
 * when a link carries none, the substitute name is used with its `\??\`
 * NT prefix taken off. Returns a counted UTF-8 string, or NULL when
 * `path` is not a symlink or cannot be read — the POSIX contract. */
char* fs_readlink_raw(const char* path) {
    if (!path) return NULL;
    if (!aether_sandbox_check_entry("fs_read", path)) return NULL;   /* the link itself, #3751 */
    size_t wp_bytes = 0;
    wchar_t* wp = fs_win_wide(path, &wp_bytes);
    if (!wp) return NULL;
    HANDLE h = CreateFileW(wp, 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    aether_caps_free(wp, wp_bytes);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    /* The link read is the one checked: its final path (#3751). */
    if (!aether_sandbox_win_handle_ok(h, path, 1, AETHER_ACCESS_READ)) {
        CloseHandle(h);
        return NULL;
    }
    size_t buf_bytes = MAXIMUM_REPARSE_DATA_BUFFER_SIZE;
    fs_win_symlink_reparse* rp = (fs_win_symlink_reparse*)aether_caps_malloc(buf_bytes);
    if (!rp) { CloseHandle(h); return NULL; }
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, rp, (DWORD)buf_bytes, &got, NULL);
    CloseHandle(h);
    AetherString* out = NULL;
    /* A junction's buffer is the symlink layout without the Flags word, so
     * its path buffer starts where Flags would be. */
    const WCHAR* pb = NULL;
    if (ok && rp->ReparseTag == IO_REPARSE_TAG_SYMLINK) pb = rp->PathBuffer;
    else if (ok && rp->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) pb = (const WCHAR*)&rp->Flags;
    if (pb) {
        const wchar_t* name;
        int len;
        if (rp->PrintNameLength > 0) {
            name = pb + rp->PrintNameOffset / sizeof(WCHAR);
            len = rp->PrintNameLength / sizeof(WCHAR);
        } else {
            name = pb + rp->SubstituteNameOffset / sizeof(WCHAR);
            len = rp->SubstituteNameLength / sizeof(WCHAR);
            if (len >= 4 && wcsncmp(name, L"\\??\\", 4) == 0) { name += 4; len -= 4; }
        }
        int u8_len = WideCharToMultiByte(CP_UTF8, 0, name, len, NULL, 0, NULL, NULL);
        if (u8_len >= 0) {
            out = string_alloc_inline((size_t)u8_len);
            if (out) WideCharToMultiByte(CP_UTF8, 0, name, len, out->data, u8_len, NULL, NULL);
        }
    }
    aether_caps_free(rp, buf_bytes);
    return (char*)out;
}

/* errno for a Win32 error, as the CRT's own calls set it: the reason
 * fs_error_message renders (#3817: the temp functions left errno 0, so
 * their error said no more than that they failed). */
static void fs_win_set_errno(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
        case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: errno = EACCES; break;
        case ERROR_NOT_SAME_DEVICE: errno = EXDEV; break;
        case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: errno = EEXIST; break;
        case ERROR_DISK_FULL: errno = ENOSPC; break;
        default: errno = EIO; break;
    }
}
#ifndef STATUS_DELETE_PENDING
#define STATUS_DELETE_PENDING ((LONG)0xC0000056L)
#endif

/* The NTSTATUS the last failed call on this thread ended with: what a
 * Win32 error folds away (ACCESS_DENIED is also a name deleted but still
 * held open). 0 when ntdll has no RtlGetLastNtStatus. */
static LONG fs_win_last_nt_status(void) {
    typedef LONG (NTAPI* last_status_fn)(void);
    HMODULE m = GetModuleHandleW(L"ntdll.dll");
    FARPROC p = m ? GetProcAddress(m, "RtlGetLastNtStatus") : NULL;
    last_status_fn f;
    memcpy(&f, &p, sizeof f);
    return f ? f() : 0;
}

/* Each call's names start from a place of their own: the process-wide count
 * of calls, as aether_sandbox_temp_in mixes in its own (#3817). */
static volatile LONG g_fs_win_temp_calls = 0;

/* Windows has no mkdtemp/mkstemp. fs.make_temp_dir and fs.make_temp_file
 * outside an enforce block make a fresh name in `dir` as the enforce block's
 * aether_sandbox_temp_in does, named as GetTempFileNameA names one: up to
 * three characters of the prefix, four hex digits and ".tmp". It is made
 * with CreateFileW (CREATE_NEW: nothing that exists is opened) or
 * CreateDirectoryW, past MAX_PATH on its long form (fs_win_wide, #3850);
 * GetTempFileNameA, which this used, takes no directory past MAX_PATH less
 * 14. A name in use, or one deleted but still held open (no create takes it
 * until the last handle closes), is passed over for the next. The path
 * returned is `dir` as given and the name; a file comes back closed and
 * empty. NULL with errno set otherwise. */
static char* fs_win_temp_in(const char* dir, const char* prefix, int is_dir) {
    char pre[16];
    size_t pl = 0;
    for (int c = 0; c < 3 && prefix[pl]; c++) {   /* a UTF-8 sequence whole */
        size_t n = 1;
        while (prefix[pl + n] && ((unsigned char)prefix[pl + n] & 0xC0) == 0x80) n++;
        if (pl + n >= sizeof pre) break;
        memcpy(pre + pl, prefix + pl, n);
        pl += n;
    }
    pre[pl] = '\0';
    size_t dl = strlen(dir);
    int sep = dl && dir[dl - 1] != '\\' && dir[dl - 1] != '/';
    size_t cap = dl + (size_t)sep + pl + 9;   /* four hex digits, ".tmp", NUL */
    char* out = (char*)aether_caps_malloc(cap);
    if (!out) {
        errno = ENOMEM;
        return NULL;
    }
    unsigned seed = (unsigned)GetTickCount() ^ ((unsigned)GetCurrentProcessId() << 16) ^
                    ((unsigned)InterlockedIncrement(&g_fs_win_temp_calls) * 0x9E3779B9u);
    DWORD err = ERROR_FILE_EXISTS;
    for (int attempt = 0; attempt < 256; attempt++) {
        seed = seed * 1103515245u + 12345u;
        snprintf(out, cap, "%s%s%s%04X.tmp", dir, sep ? "\\" : "", pre, (seed >> 8) & 0xFFFF);
        size_t wb = 0;
        wchar_t* w = fs_win_wide(out, &wb);
        if (!w) {
            aether_caps_free(out, cap);
            errno = ENOMEM;
            return NULL;
        }
        BOOL ok;
        if (is_dir) {
            ok = CreateDirectoryW(w, NULL);
        } else {
            HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, NULL);
            ok = h != INVALID_HANDLE_VALUE;
            if (ok) CloseHandle(h);
        }
        err = ok ? ERROR_SUCCESS : GetLastError();
        LONG nt = ok ? 0 : fs_win_last_nt_status();
        aether_caps_free(w, wb);
        if (ok) {
            char* made = (char*)string_new(out);
            aether_caps_free(out, cap);
            return made;
        }
        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS ||
            (err == ERROR_ACCESS_DENIED && nt == STATUS_DELETE_PENDING))
            continue;
        break;
    }
    aether_caps_free(out, cap);
    fs_win_set_errno(err);
    return NULL;
}

char* fs_make_temp_dir_raw(const char* dir, const char* prefix) {
    errno = 0; /* fs.make_temp_*'s error reads errno: only this call's (#3817) */
    if (!dir) dir = ".";
    if (!prefix) prefix = "ae";
    char* made_out = NULL;
    if (fs_temp_checked(dir, prefix, 1, &made_out)) return made_out;
    if (!aether_sandbox_check("fs_write", dir)) return NULL;
    return fs_win_temp_in(dir, prefix, 1);
}
char* fs_make_temp_file_raw(const char* dir, const char* prefix) {
    errno = 0; /* fs.make_temp_*'s error reads errno: only this call's (#3817) */
    if (!dir) dir = ".";
    if (!prefix) prefix = "ae";
    char* made_out = NULL;
    if (fs_temp_checked(dir, prefix, 0, &made_out)) return made_out;
    if (!aether_sandbox_check("fs_write", dir)) return NULL;
    return fs_win_temp_in(dir, prefix, 0);
}
/* 1 when `path` is a link itself, not what it points at: the directory
 * entry's reparse tag says so without opening anything. A link here is any
 * name-surrogate reparse point, a symbolic link or a junction (a mount
 * point): both redirect path resolution to another name, which is what a
 * caller asking this question has to know. Counting only symlinks let
 * archive extraction write through a junction (`mklink /J`, which needs no
 * privilege) to a directory outside its destination. Other reparse points
 * (deduplication, cloud placeholders) are not name surrogates and stay
 * ordinary files. */
int fs_is_symlink(const char* path) {
    if (!path) return 0;
    {
        AetherSandboxStat ls;
        int r = fs_sbx_lookup(path, 1, &ls);
        if (r) return r > 0 && ls.kind == AETHER_SANDBOX_KIND_SYMLINK;
    }
    if (!aether_sandbox_check_entry("fs_read", path)) return 0;   /* the link itself, #3751 */
    size_t wp_bytes = 0;
    wchar_t* wp = fs_win_wide(path, &wp_bytes);
    if (!wp) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    aether_caps_free(wp, wp_bytes);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           IsReparseTagNameSurrogate(fd.dwReserved0);
}
int fs_is_socket(const char* p) { (void)p; return 0; }
/* The OS step of fs_unlink_raw: remove a file or a symlink, never a
 * directory, the POSIX contract. A link to a directory is a directory entry
 * to Windows, so it is removed with RemoveDirectoryW, which takes the link
 * and leaves the target. A real directory is KIND_IS_DIR, as on POSIX. */
static int fs_unlink_os(const char* path) {
    if (aether_sandbox_levels_here() > 0) {
        /* Opened (not followed) with DELETE, its final path verified, and
         * removed by its disposition (#3751). */
        if (aether_sandbox_unlink(path) == 0) return aether_fs_win_kind(ERROR_SUCCESS);
        if (errno == EISDIR) {
            aether_fs_win_kind(ERROR_ACCESS_DENIED);
            return AETHER_FS_KIND_IS_DIR;
        }
        return aether_fs_win_kind(GetLastError());
    }
    size_t wp_bytes = 0;
    wchar_t* wp = fs_win_wide(path, &wp_bytes);
    if (!wp) return AETHER_FS_KIND_INVALID;
    DWORD attrs = GetFileAttributesW(wp);
    BOOL is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    BOOL is_link = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
                   fs_is_symlink(path);
    if (is_dir && !is_link) {
        aether_caps_free(wp, wp_bytes);
        aether_fs_win_kind(ERROR_ACCESS_DENIED);   /* what DeleteFileW says for one */
        return AETHER_FS_KIND_IS_DIR;
    }
    BOOL ok = is_dir ? RemoveDirectoryW(wp) : DeleteFileW(wp);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    aether_caps_free(wp, wp_bytes);
    return aether_fs_win_kind(err);
}

#endif // !_WIN32

// ---------------------------------------------------------------------
// Durable/atomic/stat helpers. Cross-platform — rely on fopen + stat +
// rename which exist on both POSIX and Windows CRT. The POSIX-specific
// fsync path is guarded by #ifndef _WIN32; Windows gets a best-effort
// fflush (no FlushFileBuffers call for v1 — good enough for the
// atomicity guarantee, since rename itself is still the durable step).
// ---------------------------------------------------------------------

#include <time.h>

/* The writers below leave errno saying why they returned 0, for
 * fs_error_message: the failing call's own errno (saved across the cleanup
 * that follows it), EACCES for a sandbox refusal, and 0 for a bad argument,
 * which has no OS reason and takes the caller's fallback text. */
int fs_write_binary_raw(const char* path, const char* data, int length) {
    if (!path || length < 0 || (length > 0 && !data)) { errno = 0; return 0; }

    size_t want;
    const char* bytes = fs_unwrap_bytes(data, length, &want);

    // fs_write, and the file opened is the one checked (#3751).
    FILE* fp = (FILE*)aether_sandbox_fopen(path, "wb");
    if (!fp) return 0;

    size_t written = (want > 0) ? fwrite(bytes, 1, want, fp) : 0;
    int fwrite_ok = (written == want);
    int err_save = 0;
    if (!fwrite_ok) {
        err_save = errno;
    }

    int close_ok = (fclose(fp) == 0);
    if (fwrite_ok && !close_ok) {
        err_save = errno;
    }

    if (!fwrite_ok || !close_ok) {
        errno = err_save;
        return 0;
    }

    // Non-atomic: on failure, the caller sees a partial file. This is
    // the explicit contract — use fs_write_atomic_raw when that's not
    // acceptable.
    return 1;
}

/* rename(2), replacing `to` when it exists, on every platform. The CRT's
 * rename on Windows refuses an existing destination, so fs.rename and
 * fs.write_atomic failed there exactly where a replacement is the point
 * (and write_atomic deleted the destination first, so a reader could find
 * it missing). MoveFileExW with MOVEFILE_REPLACE_EXISTING replaces it in
 * one call; without MOVEFILE_COPY_ALLOWED a move across volumes fails, as
 * EXDEV does. `durable` adds MOVEFILE_WRITE_THROUGH, so the call returns
 * once the move is on the disk, as write_atomic needs; rename(2) has no
 * such flag, and POSIX callers sync what they need themselves. 0, or -1
 * with errno set. */
static int aether_fs_rename_over(const char* from, const char* to, int durable) {
#ifdef _WIN32
    size_t fb = 0, tb = 0;
    wchar_t* wf = fs_win_wide(from, &fb);
    wchar_t* wt = wf ? fs_win_wide(to, &tb) : NULL;
    if (!wf || !wt) {
        if (wf) aether_caps_free(wf, fb);
        errno = EINVAL;
        return -1;
    }
    DWORD flags = MOVEFILE_REPLACE_EXISTING;
    if (durable) flags |= MOVEFILE_WRITE_THROUGH;
    BOOL ok = MoveFileExW(wf, wt, flags);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    aether_caps_free(wf, fb);
    aether_caps_free(wt, tb);
    if (ok) return 0;
    fs_win_set_errno(err);
    return -1;
#else
    (void)durable;
    return rename(from, to);
#endif
}

/* fs.write_atomic inside an enforce block (#3751): `fd` is the temporary
 * aether_sandbox_stage_begin made in the directory `path` resolves to; it is
 * written, synced, and renamed onto `path` from that directory, or removed
 * on a failure. 1, or 0 with errno saying why. */
static int fs_write_staged(int fd, AetherSandboxStaged* staged, const char* bytes, size_t want) {
#ifdef _WIN32
    FILE* fp = _fdopen(fd, "wb");
#else
    FILE* fp = fdopen(fd, "wb");
#endif
    if (!fp) {
        int err = errno;
#ifdef _WIN32
        _close(fd);
#else
        close(fd);
#endif
        aether_sandbox_stage_abort(staged);
        errno = err;
        return 0;
    }
    int ok = want == 0 || fwrite(bytes, 1, want, fp) == want;
    int err = ok ? 0 : errno;
    if (ok && fflush(fp) != 0) { ok = 0; err = errno; }
#ifndef _WIN32
    if (ok && fsync(fileno(fp)) != 0) { ok = 0; err = errno; }
#else
    if (ok && _commit(_fileno(fp)) != 0) { ok = 0; err = errno; }
#endif
    if (fclose(fp) != 0 && ok) { ok = 0; err = errno; }
    if (!ok) {
        aether_sandbox_stage_abort(staged);
        errno = err;
        return 0;
    }
    return aether_sandbox_stage_commit(staged) == 0 ? 1 : 0;
}

int fs_write_atomic_raw(const char* path, const char* data, int length) {
    if (!path || length < 0 || (length > 0 && !data)) { errno = 0; return 0; }
    size_t want;
    const char* bytes = fs_unwrap_bytes(data, length, &want);

    // Inside an enforce block the temporary is made, and renamed onto
    // `path`, from the directory `path` resolves to (#3751).
    AetherSandboxStaged staged;
    int sfd = aether_sandbox_stage_begin(path, &staged);
    if (sfd == -1) return 0;   // refused (EACCES) or failed, errno set
    if (sfd >= 0) return fs_write_staged(sfd, &staged, bytes, want);

    // The rename below replaces the name itself: it is checked (#3751).
    if (!aether_sandbox_check_entry("fs_write", path)) { errno = EACCES; return 0; }

    // Build a tmp path <path>.tmp.<pid>.<counter>. The counter keeps
    // concurrent writers from the same PID (unlikely but cheap to
    // guard against) from stomping each other's tmp files.
    static unsigned long s_counter = 0;
    char tmp[4096];
    int plen = (int)strlen(path);
    if (plen <= 0 || plen >= (int)sizeof(tmp) - 32) {
        errno = 0;
        return 0;
    }
    long pid =
#ifdef _WIN32
        (long)_getpid();
#else
        (long)getpid();
#endif
    unsigned long n = ++s_counter;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%lu", path, pid, n);

    // CVE-class: an attacker who can predict the tmp filename (and
    // both pid + counter are predictable) could plant a symlink at
    // the tmp path before this open and have the subsequent fwrite
    // overwrite the symlink's target. The previous `fopen(tmp, "wb")`
    // followed symlinks happily.
    //
    // Fix: open with O_CREAT | O_EXCL — refuses to open if `tmp`
    // already exists (a symlink, regular file, or any other file
    // type). On POSIX additionally pass O_NOFOLLOW as defence-in-
    // depth: if `tmp` somehow appears as a symlink between the EXCL
    // check and the create, the kernel still refuses to follow.
    //
    // Permissions track what the previous fopen would have produced:
    // 0666 modified by the process umask (so users with a relaxed
    // umask still get group/world write if that's their convention).
#ifdef _WIN32
    int fd = fs_win_open(tmp,
                         _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                         _S_IREAD | _S_IWRITE);
#elif defined(__wasi__)
    /* WASI has no umask: permissions are the host runtime's business under
     * its capability model, and there is no process-wide mask to consult.
     * Pass 0666 unmodified and let the host apply whatever policy it has.
     * O_NOFOLLOW is likewise absent from wasi-libc's fcntl.h. */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0666);
#else
    mode_t um = umask(0);
    umask(um);
    // The temporary stands for `path`, checked above: say so to the
    // LD_PRELOAD library for this one open, so a grant on `path` covers it
    // there as it does here (aether_sandbox.h, aether_sandbox_stage).
    aether_sandbox_stage(tmp, path);
    int fd = open(tmp,
                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                  0666 & ~um);
    aether_sandbox_stage(NULL, NULL);   // sets no errno
#endif
    if (fd < 0) return 0;
#ifdef _WIN32
    FILE* fp = _fdopen(fd, "wb");
#else
    FILE* fp = fdopen(fd, "wb");
#endif
    if (!fp) {
        int err_save = errno;
#ifdef _WIN32
        _close(fd);
        fs_win_unlink(tmp);
#else
        close(fd);
        aether_sandbox_stage(tmp, path);
        unlink(tmp);
        aether_sandbox_stage(NULL, NULL);
#endif
        errno = err_save;
        return 0;
    }

    size_t written = (want > 0) ? fwrite(bytes, 1, want, fp) : 0;
    int fwrite_ok = (written == want);
    int err_save = 0;
    if (!fwrite_ok) {
        err_save = errno;
    }

#ifndef _WIN32
    // Flush + fsync before rename. Without fsync a power loss between
    // the rename and the kernel flushing the tmp's data could leave
    // the destination pointing at zero-length or garbage contents.
    int fsync_ok = 1;
    if (fwrite_ok) {
        if (fflush(fp) != 0) {
            fsync_ok = 0;
            err_save = errno;
        } else if (aether_fs_sync_fd(fileno(fp)) != 0) {
            fsync_ok = 0;
            err_save = errno;
        }
    }
#else
    // _commit is Windows' fsync (FlushFileBuffers): the data is on the
    // disk before the rename below, which waits for its own write too.
    int fsync_ok = 1;
    if (fwrite_ok) {
        if (fflush(fp) != 0) {
            fsync_ok = 0;
            err_save = errno;
        } else if (_commit(_fileno(fp)) != 0) {
            fsync_ok = 0;
            err_save = errno;
        }
    }
#endif

    if (fclose(fp) != 0) {
        if (fwrite_ok && fsync_ok) {
            fsync_ok = 0;
            err_save = errno;
        }
    }

    // The temporary's removal and its rename over `path` are staged as its
    // open was: under the preload they are checked as writes of `path`
    // (#3751, which wraps rename, unlink and remove there).
    if (!fwrite_ok || !fsync_ok) {
        aether_sandbox_stage(tmp, path);
        fs_remove_named(tmp);  // don't leak a half-written tmp file
        aether_sandbox_stage(NULL, NULL);
        errno = err_save;
        return 0;
    }

    // rename(2) is atomic on POSIX when src and dst are on the same
    // filesystem — which they always are here, since we put the tmp
    // right next to the destination. aether_fs_rename_over replaces the
    // destination on Windows too, in one MoveFileExW, so a reader there
    // never finds it missing either.
    aether_sandbox_stage(tmp, path);
    if (aether_fs_rename_over(tmp, path, 1) != 0) {
        int err_rename = errno;
        fs_remove_named(tmp);
        aether_sandbox_stage(NULL, NULL);
        errno = err_rename;
        return 0;
    }
    aether_sandbox_stage(NULL, NULL);
    return 1;
}

int fs_rename_raw(const char* from, const char* to) {
    if (!from || !to) { errno = 0; return 0; }
    // Both names are checked themselves (a symlink is moved, not what it
    // leads to), and on POSIX renamed as checked (#3751). The source is read
    // as well as removed: its contents go on to be readable at `to`.
    if (!aether_sandbox_check_entry("fs_read", from)) {
        errno = EACCES;
        return 0;
    }
#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) return aether_sandbox_rename(from, to) == 0 ? 1 : 0;
    if (!aether_sandbox_check_entry("fs_write", from) || !aether_sandbox_check_entry("fs_write", to)) {
        errno = EACCES;
        return 0;
    }
    return aether_fs_rename_over(from, to, 0) == 0 ? 1 : 0;
#else
    return aether_sandbox_rename(from, to) == 0 ? 1 : 0;
#endif
}

// Kind encoding for fs_stat_raw's out_kind:
//   1 = regular file, 2 = directory, 3 = symlink, 4 = other.
// A symlink is reported as kind 3 even if its target is a file or
// directory — lstat(2) never follows. Callers that want "size of
// the target" should readlink + stat the target explicitly.
#define FS_STAT_KIND_FILE    1
#define FS_STAT_KIND_DIR     2
#define FS_STAT_KIND_SYMLINK 3
#define FS_STAT_KIND_OTHER   4
// #1368: sockets, FIFOs and devices previously all collapsed into OTHER (4),
// making an AF_UNIX socket indistinguishable from a FIFO. Give them distinct
// kinds so callers can identify e.g. a podman/docker socket lexically. These
// are POSIX-only (the S_IS* macros below are guarded #ifndef _WIN32); on
// Windows such nodes keep reporting OTHER. Additive — existing callers that
// only test 1..4 are unaffected.
#define FS_STAT_KIND_SOCKET  5
#define FS_STAT_KIND_FIFO    6
#define FS_STAT_KIND_DEVICE  7

int fs_stat_raw(const char* path, int* out_kind,
                int64_t* out_size, int64_t* out_mtime) {
    if (!path) {
        if (out_kind)  *out_kind  = 0;
        if (out_size)  *out_size  = 0;
        if (out_mtime) *out_mtime = 0;
        return 0;
    }
    aether_stat64_t st;
    AetherSandboxStat ls;
    int looked = fs_sbx_lookup(path, FS_NOFOLLOW_POSIX, &ls);
    if (looked > 0) {
        memset(&st, 0, sizeof st);
        st.st_mode = ls.mode;
        st.st_size = ls.size;
        st.st_mtime = ls.mtime;
    }
    if (looked < 0 || (looked == 0 && !(FS_NOFOLLOW_POSIX ? aether_sandbox_check_entry("fs_read", path)
                                                         : aether_sandbox_check("fs_read", path)))) {
        if (out_kind)  *out_kind  = 0;
        if (out_size)  *out_size  = 0;
        if (out_mtime) *out_mtime = 0;
        return 0;
    }

#ifdef _WIN32
    /* The CRT has no lstat, and _stati64 follows a link to its target, so a
     * link read as what it points at (and a dangling one as missing) where
     * lstat on a Unix reports the link. The directory entry says whether the
     * name is a link (a symbolic link or a junction, as fs_is_symlink counts
     * them) and carries the link's own size and time. */
    if (!looked) {
        size_t wp_bytes = 0;
        wchar_t* wp = fs_win_wide(path, &wp_bytes);
        if (wp) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(wp, &fd);
            aether_caps_free(wp, wp_bytes);
            if (h != INVALID_HANDLE_VALUE) {
                FindClose(h);
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    IsReparseTagNameSurrogate(fd.dwReserved0)) {
                    uint64_t t = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                                 fd.ftLastWriteTime.dwLowDateTime;
                    if (out_kind)  *out_kind  = FS_STAT_KIND_SYMLINK;
                    if (out_size)  *out_size  = (int64_t)(((uint64_t)fd.nFileSizeHigh << 32) |
                                                          fd.nFileSizeLow);
                    if (out_mtime) *out_mtime = (int64_t)(t / 10000000ULL) - 11644473600LL;
                    return 1;
                }
            }
        }
    }
#endif
#ifndef _WIN32
    if (!looked && aether_lstat64(path, &st) != 0) {
#else
    if (!looked && aether_stat64(path, &st) != 0) {
#endif
        if (out_kind)  *out_kind  = 0;
        if (out_size)  *out_size  = 0;
        if (out_mtime) *out_mtime = 0;
        return 0;
    }

    int kind;
#ifndef _WIN32
    if (S_ISLNK(st.st_mode))       kind = FS_STAT_KIND_SYMLINK;
    else
#endif
    if (S_ISREG(st.st_mode))       kind = FS_STAT_KIND_FILE;
    else if (S_ISDIR(st.st_mode))  kind = FS_STAT_KIND_DIR;
#ifndef _WIN32
    // #1368: distinguish sockets / FIFOs / devices (POSIX only; the MSVC
    // stat model has no S_ISSOCK/S_ISFIFO and its S_ISCHR/S_ISBLK cover
    // console/pipe handles, so Windows keeps these as OTHER).
    else if (S_ISSOCK(st.st_mode)) kind = FS_STAT_KIND_SOCKET;
    else if (S_ISFIFO(st.st_mode)) kind = FS_STAT_KIND_FIFO;
    else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) kind = FS_STAT_KIND_DEVICE;
#endif
    else                           kind = FS_STAT_KIND_OTHER;

    if (out_kind)  *out_kind  = kind;
    if (out_size)  *out_size  = (int64_t)st.st_size;
    if (out_mtime) *out_mtime = (int64_t)st.st_mtime;
    return 1;
}

// Thread-local cache for the split fs_try_stat / fs_get_stat_* pair.
// Storing last-stat result here lets Aether callers work without
// allocating C out-params. The trio is called sequentially by the
// Aether-side file_stat wrapper, so the cache only has to survive
// that short window on the calling thread.
#if defined(AETHER_NO_THREADING)
/* A cooperative build has no thread-locals of Aether's own: ESP-IDF would put
 * each on every FreeRTOS task's stack. The caches below are blocks of the
 * calling task's execution context instead (aether_context_local, docs/
 * design/task-execution-contexts.md), made at first use; with no memory for
 * one the call panics rather than share another task's. */
static void* fs_context_block(const void* key, size_t size, void (*release)(void*)) {
    void* b = aether_context_local(key, size, release);
    if (!b) aether_panic("fs: no memory for this task's result cache");
    return b;
}
typedef struct { int kind; int64_t size; int64_t mtime; } FsStatCache;
static const char s_last_key = 0;
#define fs_stat_cache() ((FsStatCache*)fs_context_block(&s_last_key, sizeof(FsStatCache), NULL))
#define s_last_kind  (fs_stat_cache()->kind)
#define s_last_size  (fs_stat_cache()->size)
#define s_last_mtime (fs_stat_cache()->mtime)
#else
#if defined(__GNUC__) || defined(__clang__)
  #define AETHER_FS_TLS __thread
#else
  #define AETHER_FS_TLS
#endif
static AETHER_FS_TLS int     s_last_kind  = 0;
static AETHER_FS_TLS int64_t s_last_size  = 0;
static AETHER_FS_TLS int64_t s_last_mtime = 0;
#endif

int fs_try_stat(const char* path) {
    int k = 0;
    int64_t sz = 0, mt = 0;
    int ok = fs_stat_raw(path, &k, &sz, &mt);
    if (!ok) {
        s_last_kind = 0; s_last_size = 0; s_last_mtime = 0;
        return 0;
    }
    s_last_kind = k; s_last_size = sz; s_last_mtime = mt;
    return 1;
}

int     fs_get_stat_kind(void)  { return s_last_kind;  }
int64_t fs_get_stat_size(void)  { return s_last_size;  }
int64_t fs_get_stat_mtime(void) { return s_last_mtime; }

/* statvfs (#1117): exact filesystem byte counts for the filesystem containing
 * `path`. Split try/get pair, same TLS pattern as fs_try_stat, so the Aether
 * wrapper reads three int64 fields without C out-params. total/free/avail are
 * bytes; `avail` is the space usable by an unprivileged process (f_bavail),
 * which is the one callers usually want for "how much can I actually write".
 * On Windows, GetDiskFreeSpaceExW on the volume `path` is on (found with
 * GetVolumePathNameW, so a file's path works as it does with statvfs). */
#if defined(AETHER_NO_THREADING)
typedef struct { int64_t total; int64_t free_bytes; int64_t avail; } FsVfsCache;
static const char s_vfs_key = 0;
#define fs_vfs_cache() ((FsVfsCache*)fs_context_block(&s_vfs_key, sizeof(FsVfsCache), NULL))
#define s_vfs_total (fs_vfs_cache()->total)
#define s_vfs_free  (fs_vfs_cache()->free_bytes)
#define s_vfs_avail (fs_vfs_cache()->avail)
#else
static AETHER_FS_TLS int64_t s_vfs_total = 0;
static AETHER_FS_TLS int64_t s_vfs_free  = 0;
static AETHER_FS_TLS int64_t s_vfs_avail = 0;
#endif

int fs_try_statvfs(const char* path) {
    s_vfs_total = 0; s_vfs_free = 0; s_vfs_avail = 0;
    if (!path) return 0;
    if (!aether_sandbox_check("fs_read", path)) return 0;   /* #3743 */
#ifdef _WIN32
    size_t wbytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wbytes);
    if (!wpath) return 0;
    /* GetVolumePathNameW only parses: a path that is not there still names
     * a volume. statvfs fails on one, so this does too. */
    if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) {
        aether_caps_free(wpath, wbytes);
        return 0;
    }
    wchar_t root[MAX_PATH + 1];
    BOOL found = GetVolumePathNameW(wpath, root, MAX_PATH + 1);
    aether_caps_free(wpath, wbytes);
    if (!found) return 0;
    ULARGE_INTEGER avail, total, free_bytes;
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &free_bytes)) return 0;
    s_vfs_total = (int64_t)total.QuadPart;
    s_vfs_free  = (int64_t)free_bytes.QuadPart;
    s_vfs_avail = (int64_t)avail.QuadPart;
    return 1;
#else
    struct statvfs st;
    if (aether_sandbox_levels_here() > 0) {
        /* Asked of a descriptor the walk opened, as checked (#3751). */
        int fd = aether_sandbox_open_lookup(path);
        if (fd < 0) return 0;
        int r = fstatvfs(fd, &st);
        close(fd);
        if (r != 0) return 0;
    } else if (statvfs(path, &st) != 0) {
        return 0;
    }
    /* f_frsize is the fundamental block size for the byte math; fall back to
     * f_bsize if a platform reports frsize as 0. */
    uint64_t unit = st.f_frsize ? (uint64_t)st.f_frsize : (uint64_t)st.f_bsize;
    s_vfs_total = (int64_t)((uint64_t)st.f_blocks * unit);
    s_vfs_free  = (int64_t)((uint64_t)st.f_bfree  * unit);
    s_vfs_avail = (int64_t)((uint64_t)st.f_bavail * unit);
    return 1;
#endif
}

int64_t fs_get_statvfs_total(void) { return s_vfs_total; }
int64_t fs_get_statvfs_free(void)  { return s_vfs_free;  }
int64_t fs_get_statvfs_avail(void) { return s_vfs_avail; }

/* Mount enumeration (#1118): fs_try_mounts loads a thread-local table
 * (freeing the previous one), returns the entry count, -1 on failure.
 * The per-entry getters return pointers BORROWED from that table,
 * valid until the next fs_try_mounts / fs_release_mounts on the same
 * thread. Backends: Linux /proc/self/mountinfo (octal escapes
 * decoded), macOS + BSDs getmntinfo(3), Windows drive letters via
 * GetLogicalDriveStrings + GetVolumeInformation. */

typedef struct {
    char* source;
    char* point;
    char* fstype;
    char* options;
} AetherMountEntry;

#if defined(AETHER_NO_THREADING)
typedef struct { AetherMountEntry* mounts; int count; } FsMountTable;
static const char s_mounts_key = 0;
static void fs_mount_table_release(void* p) {
    FsMountTable* t = (FsMountTable*)p;
    for (int i = 0; i < t->count; i++) {
        free(t->mounts[i].source);
        free(t->mounts[i].point);
        free(t->mounts[i].fstype);
        free(t->mounts[i].options);
    }
    free(t->mounts);
}
#define fs_mount_table() ((FsMountTable*)fs_context_block(&s_mounts_key, sizeof(FsMountTable), fs_mount_table_release))
#define s_mounts      (fs_mount_table()->mounts)
#define s_mount_count (fs_mount_table()->count)
#else
static AETHER_FS_TLS AetherMountEntry* s_mounts = NULL;
static AETHER_FS_TLS int s_mount_count = 0;
#endif

void fs_release_mounts(void) {
    for (int i = 0; i < s_mount_count; i++) {
        free(s_mounts[i].source);
        free(s_mounts[i].point);
        free(s_mounts[i].fstype);
        free(s_mounts[i].options);
    }
    free(s_mounts);
    s_mounts = NULL;
    s_mount_count = 0;
}

static int fs_mounts_append(const char* src, const char* pt,
                            const char* ty, const char* op) {
    AetherMountEntry* grown = (AetherMountEntry*)realloc(
        s_mounts, (size_t)(s_mount_count + 1) * sizeof(AetherMountEntry));
    if (!grown) return 0;
    s_mounts = grown;
    s_mounts[s_mount_count].source  = strdup(src ? src : "");
    s_mounts[s_mount_count].point   = strdup(pt  ? pt  : "");
    s_mounts[s_mount_count].fstype  = strdup(ty  ? ty  : "");
    s_mounts[s_mount_count].options = strdup(op  ? op  : "");
    if (!s_mounts[s_mount_count].source || !s_mounts[s_mount_count].point ||
        !s_mounts[s_mount_count].fstype || !s_mounts[s_mount_count].options) {
        free(s_mounts[s_mount_count].source);
        free(s_mounts[s_mount_count].point);
        free(s_mounts[s_mount_count].fstype);
        free(s_mounts[s_mount_count].options);
        return 0;
    }
    s_mount_count++;
    return 1;
}

#if defined(__linux__)
/* mountinfo escapes space/tab/newline/backslash as \040-style octal;
 * decode in place so mountpoints with spaces round-trip. */
static void fs_mountinfo_unescape(char* s) {
    char* w = s;
    for (char* r = s; *r; ) {
        if (r[0] == '\\' && r[1] >= '0' && r[1] <= '7' &&
            r[2] >= '0' && r[2] <= '7' && r[3] >= '0' && r[3] <= '7') {
            *w++ = (char)(((r[1] - '0') << 6) | ((r[2] - '0') << 3) | (r[3] - '0'));
            r += 4;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}
#endif

int fs_try_mounts(void) {
    fs_release_mounts();
    /* The mount table is checked as the file Linux reads it from, on every
     * platform, so the one grant (fs_read "/proc/self/mountinfo") lets a
     * program read it wherever it runs; getmntinfo and the drive list
     * were not checked at all. */
    if (!aether_sandbox_check("fs_read", "/proc/self/mountinfo")) return -1;
#if defined(__linux__)
    FILE* fp = (FILE*)aether_sandbox_fopen("/proc/self/mountinfo", "r");   /* opened as checked, #3751 */
    if (!fp) return -1;
    char line[4096];
    while (fgets(line, sizeof(line), fp)) {
        /* Format: ID PARENT MAJ:MIN ROOT MOUNTPOINT OPTIONS [optional...]
         *         - FSTYPE SOURCE SUPEROPTIONS                          */
        char* fields[8] = {0};
        int nf = 0;
        char* save = NULL;
        char* sep = strstr(line, " - ");
        if (!sep) continue;
        *sep = '\0';
        for (char* tok = strtok_r(line, " ", &save);
             tok && nf < 8; tok = strtok_r(NULL, " ", &save)) {
            fields[nf++] = tok;
        }
        if (nf < 6) continue;
        char* tail = sep + 3;
        char* tsave = NULL;
        char* fstype = strtok_r(tail, " ", &tsave);
        char* source = strtok_r(NULL, " ", &tsave);
        if (!fstype || !source) continue;
        char* nl = strchr(source, '\n');
        if (nl) *nl = '\0';
        fs_mountinfo_unescape(fields[4]);
        fs_mountinfo_unescape(source);
        if (!fs_mounts_append(source, fields[4], fstype, fields[5])) {
            fclose(fp);
            fs_release_mounts();
            return -1;
        }
    }
    fclose(fp);
    return s_mount_count;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    /* macOS / FreeBSD / OpenBSD share the `struct statfs` getmntinfo(3).
     * NetBSD's getmntinfo fills a `struct statvfs` whose flag field is
     * `f_flag`, not `f_flags`, with the same names otherwise (built and
     * run on NetBSD 11.1). */
#if defined(__NetBSD__)
    typedef struct statvfs ae_mnt_t;
#define AE_MNT_FLAGS(m) ((m).f_flag)
#else
    typedef struct statfs ae_mnt_t;
#define AE_MNT_FLAGS(m) ((m).f_flags)
#endif
    /* The optional mount flags this platform actually has. A flag is listed
     * only where the OS defines it, so the table IS the platform's flag set
     * rather than a full list with substitutes for the missing entries.
     * MNT_NODEV is the reason this is a table: nodev became a no-op on
     * FreeBSD and the macro was removed in FreeBSD 10, so a FreeBSD mount
     * has no nodev state and must report none, while macOS and OpenBSD
     * still carry it. MNT_RDONLY is not here because it is not optional:
     * every entry reports ro or rw. */
    static const struct { unsigned long long mask; const char* name; }
    k_optional_mount_flags[] = {
        { MNT_NOSUID, ",nosuid" },
#ifdef MNT_NODEV
        { MNT_NODEV,  ",nodev"  },
#endif
        { MNT_NOEXEC, ",noexec" },
    };
    ae_mnt_t* mntbuf = NULL;
    int n = getmntinfo(&mntbuf, MNT_NOWAIT);
    if (n <= 0) return -1;
    for (int i = 0; i < n; i++) {
        char opts[128];
        int used = snprintf(opts, sizeof(opts), "%s",
                            (AE_MNT_FLAGS(mntbuf[i]) & MNT_RDONLY) ? "ro" : "rw");
        if (used < 0) return -1;
        for (size_t k = 0;
             k < sizeof(k_optional_mount_flags) / sizeof(k_optional_mount_flags[0]);
             k++) {
            if (!((unsigned long long)AE_MNT_FLAGS(mntbuf[i]) & k_optional_mount_flags[k].mask))
                continue;
            int w = snprintf(opts + used, sizeof(opts) - (size_t)used, "%s",
                             k_optional_mount_flags[k].name);
            if (w < 0 || (size_t)w >= sizeof(opts) - (size_t)used) break;
            used += w;
        }
        if (!fs_mounts_append(mntbuf[i].f_mntfromname, mntbuf[i].f_mntonname,
                              mntbuf[i].f_fstypename, opts)) {
            fs_release_mounts();
            return -1;
        }
    }
    return s_mount_count;
#elif defined(_WIN32)
    char drives[512];
    DWORD len = GetLogicalDriveStringsA(sizeof(drives), drives);
    if (len == 0 || len >= sizeof(drives)) return -1;
    for (char* d = drives; *d; d += strlen(d) + 1) {
        UINT type = GetDriveTypeA(d);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) continue;
        char fsname[64] = "";
        GetVolumeInformationA(d, NULL, 0, NULL, NULL, NULL,
                              fsname, sizeof(fsname));
        const char* opts =
            (type == DRIVE_CDROM) ? "ro" :
            (type == DRIVE_REMOVABLE) ? "rw,removable" : "rw";
        if (!fs_mounts_append(d, d, fsname, opts)) {
            fs_release_mounts();
            return -1;
        }
    }
    return s_mount_count;
#else
    return -1;
#endif
}

int fs_get_mount_count(void) { return s_mount_count; }

static const char* fs_mount_field(int i, size_t off) {
    if (i < 0 || i >= s_mount_count) return "";
    const char* p = *(char**)((char*)&s_mounts[i] + off);
    return p ? p : "";
}

const char* fs_get_mount_source(int i)  { return fs_mount_field(i, offsetof(AetherMountEntry, source)); }
const char* fs_get_mount_point(int i)   { return fs_mount_field(i, offsetof(AetherMountEntry, point)); }
const char* fs_get_mount_fstype(int i)  { return fs_mount_field(i, offsetof(AetherMountEntry, fstype)); }
const char* fs_get_mount_options(int i) { return fs_mount_field(i, offsetof(AetherMountEntry, options)); }

/* Block-device info (#1118): Linux sysfs backend. fs_try_block_info
 * accepts "/dev/sda", "sda", or a partition ("sda1", "nvme0n1p2",
 * resolved to its parent disk for the removable flag). Other
 * platforms return 0: per the stdlib's graceful-degradation
 * convention the caller gets an error, never a fabricated answer. */

#if defined(AETHER_NO_THREADING)
typedef struct { int64_t size; int removable; char transport[16]; int made; } FsBlkCache;
static const char s_blk_key = 0;
static FsBlkCache* fs_blk_cache(void) {
    FsBlkCache* b = (FsBlkCache*)fs_context_block(&s_blk_key, sizeof(FsBlkCache), NULL);
    if (!b->made) { b->removable = -1; b->made = 1; }   /* as the thread-local starts */
    return b;
}
#define s_blk_size      (fs_blk_cache()->size)
#define s_blk_removable (fs_blk_cache()->removable)
#define s_blk_transport (fs_blk_cache()->transport)
#else
static AETHER_FS_TLS int64_t s_blk_size = 0;
static AETHER_FS_TLS int     s_blk_removable = -1;
static AETHER_FS_TLS char    s_blk_transport[16] = "";
#endif

#if defined(__linux__)
/* Reads under /sys are file reads like any other, checked as fs_try_mounts
 * checks /proc/self/mountinfo (#3743). */
static int fs_read_sysfs_line(const char* path, char* out, size_t cap) {
    FILE* fp = (FILE*)aether_sandbox_fopen(path, "r");
    if (!fp) return 0;
    int ok = fgets(out, (int)cap, fp) != NULL;
    fclose(fp);
    if (!ok) return 0;
    char* nl = strchr(out, '\n');
    if (nl) *nl = '\0';
    return 1;
}
#endif

int fs_try_block_info(const char* dev) {
    s_blk_size = 0;
    s_blk_removable = -1;
    s_blk_transport[0] = '\0';
    if (!dev || !*dev) return 0;
#if defined(__linux__)
    const char* name = dev;
    if (strncmp(name, "/dev/", 5) == 0) name = dev + 5;
    for (const char* c = name; *c; c++) {
        if (!(((*c >= 'a') && (*c <= 'z')) || ((*c >= 'A') && (*c <= 'Z')) ||
              ((*c >= '0') && (*c <= '9')) || *c == '_' || *c == '-')) {
            return 0;
        }
    }
    char path[512];
    char buf[128];
    snprintf(path, sizeof(path), "/sys/class/block/%s/size", name);
    if (!fs_read_sysfs_line(path, buf, sizeof(buf))) return 0;
    s_blk_size = (int64_t)strtoll(buf, NULL, 10) * 512;

    /* removable lives on the whole disk; a partition ("sda1",
     * "nvme0n1p2") resolves to its parent via the sysfs symlink
     * (.../block/<disk>/<part>). */
    char parent[128];
    snprintf(parent, sizeof(parent), "%s", name);
    snprintf(path, sizeof(path), "/sys/class/block/%s", name);
    /* realpath writes up to PATH_MAX bytes into a caller's buffer, more
     * than any fixed one here held (#3558): it allocates the answer. The
     * device's sysfs entry is read like the files under it, so it needs
     * fs_read too (#3743); refused, the transport stays unknown, as when
     * realpath fails. */
    char* real = aether_sandbox_check("fs_read", path) ? realpath(path, NULL) : NULL;
    if (real) {
        char* blk = strstr(real, "/block/");
        if (blk) {
            blk += 7;
            char* slash = strchr(blk, '/');
            size_t plen = slash ? (size_t)(slash - blk) : strlen(blk);
            if (plen > 0 && plen < sizeof(parent)) {
                memcpy(parent, blk, plen);
                parent[plen] = '\0';
            }
        }
        if (strstr(real, "/usb"))         snprintf(s_blk_transport, sizeof(s_blk_transport), "usb");
        else if (strstr(real, "/nvme"))   snprintf(s_blk_transport, sizeof(s_blk_transport), "nvme");
        else if (strstr(real, "/virtio")) snprintf(s_blk_transport, sizeof(s_blk_transport), "virtio");
        else if (strstr(real, "/mmc"))    snprintf(s_blk_transport, sizeof(s_blk_transport), "mmc");
        else if (strstr(real, "/ata"))    snprintf(s_blk_transport, sizeof(s_blk_transport), "sata");
        free(real);
    }
    snprintf(path, sizeof(path), "/sys/class/block/%s/removable", parent);
    if (fs_read_sysfs_line(path, buf, sizeof(buf))) {
        s_blk_removable = (buf[0] == '1') ? 1 : 0;
    }
    return 1;
#else
    return 0;
#endif
}

int64_t     fs_get_block_size_bytes(void) { return s_blk_size; }
int         fs_get_block_removable(void)  { return s_blk_removable; }
const char* fs_get_block_transport(void)  { return s_blk_transport; }

/* ── Why did the last read fail? ────────────────────────────────────────────
 *
 * fs_read_binary_raw returns a bare `char*`, so a failure carries no reason —
 * which is how six distinct causes (including sandbox denial and silent
 * truncation) all surfaced to Aether as the single string "cannot read file",
 * with no path and no errno.
 *
 * Rather than change that signature (it is public and has other callers), the
 * reason is recorded here and read back by the tuple wrapper immediately after.
 * Thread-local for the same reason s_last_os_error is: concurrent readers must
 * not see each other's failures. The message buffer is TLS-owned and borrowed
 * by the caller, matching the existing `out._2` contract — the tuple's message
 * slot is a `const char*` that Aether never frees.
 */
#define AETHER_FS_READ_FAIL_NONE      0
#define AETHER_FS_READ_FAIL_INVALID   1  /* NULL path */
#define AETHER_FS_READ_FAIL_SANDBOX   2  /* policy refusal, NOT an I/O error */
#define AETHER_FS_READ_FAIL_OPEN      3  /* fopen failed — errno is the detail */
#define AETHER_FS_READ_FAIL_SEEK      4  /* not seekable (pipe, socket, /proc) */
#define AETHER_FS_READ_FAIL_ALLOC     5  /* OOM or #343 resource cap */
#define AETHER_FS_READ_FAIL_IO        6  /* fread set the error flag */
#define AETHER_FS_READ_FAIL_TRUNCATED 7  /* short read, no error: file shrank */
#define AETHER_FS_READ_FAIL_UNAVAIL   8  /* built without filesystem support */

#if defined(AETHER_NO_THREADING)
typedef struct { int why; int err; char msg[512]; int os_error; } FsReadFail;
static const char s_read_fail_key = 0;
#define fs_read_fail() ((FsReadFail*)fs_context_block(&s_read_fail_key, sizeof(FsReadFail), NULL))
#define s_read_fail_why   (fs_read_fail()->why)   /* AETHER_FS_READ_FAIL_NONE is 0 */
#define s_read_fail_errno (fs_read_fail()->err)
#define s_read_fail_msg   (fs_read_fail()->msg)
#else
static AETHER_FS_TLS int  s_read_fail_why   = AETHER_FS_READ_FAIL_NONE;
static AETHER_FS_TLS int  s_read_fail_errno = 0;
static AETHER_FS_TLS char s_read_fail_msg[512];
#endif

/* #1378: the raw OS code behind the portable kind — see fs_last_os_error().
 *
 * DEFINED here rather than forward-declared. A tentative definition
 * (`static __thread int x;` followed later by `static __thread int x = 0;`) is
 * accepted by glibc/GCC on Linux but rejected by MinGW-GCC with "redefinition
 * of 's_last_os_error'", because __thread objects do not get C's
 * tentative-definition treatment there. Both Windows CI jobs caught this after
 * Linux, Clang and macOS all built clean. */
#if defined(AETHER_NO_THREADING)
#define s_last_os_error (fs_read_fail()->os_error)
#else
static AETHER_FS_TLS int s_last_os_error = 0;
#endif

/* Thread-safe strerror into a caller buffer. Plain strerror() shares a static
 * buffer, which is exactly wrong for a runtime that spawns actor, scheduler,
 * worker and HTTP threads. The three portable spellings disagree about both
 * name and return type, hence the ladder:
 *   - Windows:      strerror_s(buf, len, err)          -> errno_t
 *   - GNU:          strerror_r(err, buf, len)          -> char* (may not use buf!)
 *   - POSIX/XSI:    strerror_r(err, buf, len)          -> int
 * Always returns a valid NUL-terminated string. */
static const char* aether_fs_strerror(int err, char* buf, size_t len) {
    if (!buf || len == 0) return "unknown error";
    buf[0] = '\0';
#if defined(_WIN32)
    if (strerror_s(buf, len, err) != 0) snprintf(buf, len, "error %d", err);
    return buf;
#elif defined(__GLIBC__) && defined(_GNU_SOURCE)
    /* GNU strerror_r may return a pointer to an internal string and leave buf
     * untouched — use whatever it hands back, not buf. */
    return strerror_r(err, buf, len);
#else
    if (strerror_r(err, buf, len) != 0) snprintf(buf, len, "error %d", err);
    return buf;
#endif
}

static void aether_fs_read_fail_reset(void) {
    s_read_fail_why = AETHER_FS_READ_FAIL_NONE;
    s_read_fail_errno = 0;
    s_read_fail_msg[0] = '\0';
}

static void aether_fs_read_fail_set(int why, int err) {
    s_read_fail_why = why;
    s_read_fail_errno = err;
    if (err) s_last_os_error = err;   /* keep fs_last_os_error() consistent */
}

/* Render the recorded failure as "<path>: <reason>".
 *
 * The path is what made this ask worth filing: a 79-target parallel build
 * reporting "cannot read file" with no path is undiagnosable. Long paths are
 * truncated from the LEFT ("...ail/of/the/path: reason") because the tail —
 * the filename — is the part that identifies the file.
 *
 * Returns a borrowed pointer into TLS, valid until the next failed read on
 * this thread. Never NULL. */
static const char* aether_fs_read_fail_message(const char* path) {
    const char* reason;
    char errbuf[128];

    switch (s_read_fail_why) {
        case AETHER_FS_READ_FAIL_INVALID:
            return "cannot read file: null path";
        case AETHER_FS_READ_FAIL_SANDBOX:
            reason = "blocked by sandbox policy (no fs_read grant for this path)";
            break;
        case AETHER_FS_READ_FAIL_ALLOC:
            reason = "cannot allocate a buffer for the file "
                     "(out of memory, or the resource cap refused it)";
            break;
        case AETHER_FS_READ_FAIL_SEEK:
            reason = s_read_fail_errno
                   ? aether_fs_strerror(s_read_fail_errno, errbuf, sizeof errbuf)
                   : "not seekable (a pipe, socket or /proc file?)";
            break;
        case AETHER_FS_READ_FAIL_TRUNCATED:
            reason = "file changed size during the read (short read)";
            break;
        case AETHER_FS_READ_FAIL_UNAVAIL:
            return "cannot read file: built without filesystem support";
        case AETHER_FS_READ_FAIL_OPEN:
        case AETHER_FS_READ_FAIL_IO:
        default:
            reason = s_read_fail_errno
                   ? aether_fs_strerror(s_read_fail_errno, errbuf, sizeof errbuf)
                   : "cannot read file";
            break;
    }

    if (!path || !*path) {
        snprintf(s_read_fail_msg, sizeof s_read_fail_msg, "%s", reason);
        return s_read_fail_msg;
    }

    /* Bound BOTH fields with precision specifiers rather than computing a
     * budget by hand. `%.*s` caps each one at compile-visible limits, so the
     * total can never exceed the buffer and gcc's -Wformat-truncation can see
     * that — an earlier hand-rolled version was correct but not *provably* so,
     * and failed the -Werror build.
     *
     * The path is truncated from the LEFT ("...tail/of/path") because the tail
     * — the filename — is what identifies the file. */
    enum { REASON_MAX = 200, PATH_MAX_SHOWN = 250 };
    size_t path_len = strlen(path);
    const char* path_shown = path;
    const char* ellipsis = "";
    if (path_len > PATH_MAX_SHOWN) {
        path_shown = path + (path_len - PATH_MAX_SHOWN);
        ellipsis = "...";
    }
    snprintf(s_read_fail_msg, sizeof s_read_fail_msg, "%s%.*s: %.*s",
             ellipsis, (int)PATH_MAX_SHOWN, path_shown, (int)REASON_MAX, reason);
    return s_read_fail_msg;
}

/* Public: format "<path>: <errno reason>" for callers that are composed in
 * Aether and so cannot reach the TLS state above directly.
 *
 * `fs.read` is the case this exists for: it is built in Aether from
 * file_open_raw + file_read_all_raw, so it cannot capture errno at the failing
 * step itself. It calls this immediately after the failure, while errno is
 * still the failing call's. Falls back to `fallback` when errno is 0 (some
 * paths fail without setting it) so the caller always gets a usable sentence.
 *
 * Returns a borrowed TLS pointer, valid until this thread's next failed read. */
const char* fs_error_message(const char* path, const char* fallback) {
    int err = errno;
    aether_fs_read_fail_reset();
    if (err) {
        s_read_fail_why = AETHER_FS_READ_FAIL_OPEN;   /* => errno rendering */
        s_read_fail_errno = err;
        s_last_os_error = err;
    } else {
        /* No errno to explain it — carry the caller's wording through the same
         * "<path>: <reason>" shaping so messages stay uniform. */
        s_read_fail_why = AETHER_FS_READ_FAIL_SEEK;
        s_read_fail_errno = 0;
        if (fallback && *fallback) {
            if (!path || !*path) return fallback;
            snprintf(s_read_fail_msg, sizeof s_read_fail_msg, "%s: %s", path, fallback);
            return s_read_fail_msg;
        }
    }
    return aether_fs_read_fail_message(path);
}

char* fs_read_binary_raw(const char* path, int* out_len) {
    if (out_len) *out_len = 0;
    /* Record WHY we are about to return NULL. Every early return below used to
     * collapse to a bare NULL, so the tuple wrapper could only ever report the
     * constant "cannot read file" — six distinct causes, one string, no path.
     * See fs_read_binary_fail_reason() for how this is turned into a message. */
    aether_fs_read_fail_reset();
    if (!path) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_INVALID, 0);
        return NULL;
    }
    /* A sandbox refusal is a POLICY decision, not an I/O error: the file may be
     * present and perfectly readable. Reporting it as a filesystem failure sends
     * whoever is debugging a grant list looking at the filesystem instead. */
    errno = 0;
    FILE* fp = (FILE*)aether_sandbox_fopen(path, "rb");   /* the file checked is the one read, #3751 */
    if (!fp && aether_sandbox_refused()) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SANDBOX, 0);
        return NULL;
    }
    if (!fp) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_OPEN, errno);
        return NULL;
    }
    if (fs_stream_is_dir(fp)) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_IO, EISDIR);
        fclose(fp); return NULL;
    }

    errno = 0;
    if (fseek(fp, 0, SEEK_END) != 0) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SEEK, errno);
        fclose(fp); return NULL;
    }
    long size = ftell(fp);
    if (size < 0) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SEEK, errno);
        fclose(fp); return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SEEK, errno);
        fclose(fp); return NULL;
    }

    // Allocate size+1 so we can append a NUL past the end — handy for
    // callers who know the content is text and want to treat it as a
    // C string. The `out_len` byte count does NOT include this NUL.
    // Cap-aware (#343): same rationale as file_read_all_raw above —
    // unbounded file size, caller-owned return.
    size_t alloc_cap = (size_t)size + 1;
    char* buf = (char*)aether_caps_malloc(alloc_cap);
    if (!buf) {
        /* Distinct from an I/O error: the read never started. Either genuine
         * OOM or the #343 resource cap refusing the allocation — telling a
         * caller "cannot read file" when their own cap denied a 2 GB read is
         * exactly the misdirection this change exists to remove. */
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_ALLOC, 0);
        fclose(fp); return NULL;
    }

    errno = 0;
    size_t read = (size > 0) ? fread(buf, 1, (size_t)size, fp) : 0;
    int read_errno = errno;
    int truncated = ferror(fp) ? 0 : 1;   /* short but no error flag => truncation */
    fclose(fp);
    if (read != (size_t)size) {
        /* Short read. Two very different causes: a real I/O error (ferror set)
         * or the file shrinking between ftell and fread — a race that silently
         * truncates the caller's data. Neither should read as "cannot read". */
        aether_fs_read_fail_set(truncated ? AETHER_FS_READ_FAIL_TRUNCATED
                                          : AETHER_FS_READ_FAIL_IO,
                                read_errno);
        aether_caps_free(buf, alloc_cap); return NULL;
    }

    buf[size] = '\0';
    if (out_len) *out_len = (int)size;
    return buf;
}

// TLS cache for the split fs_try_read_binary path. The cached buffer
// is owned here; the getter hands back a borrowed pointer valid
// until the next fs_try_read_binary call or until fs_release_read_binary
// explicitly releases it. Aether callers copy the bytes out before
// issuing another read.
#if defined(AETHER_NO_THREADING)
typedef struct { char* buf; int len; } FsReadBinary;
static const char s_read_binary_key = 0;
static void fs_read_binary_release(void* p) { free(((FsReadBinary*)p)->buf); }
#define fs_read_binary_cache() \
    ((FsReadBinary*)fs_context_block(&s_read_binary_key, sizeof(FsReadBinary), fs_read_binary_release))
#define s_read_binary_buf (fs_read_binary_cache()->buf)
#define s_read_binary_len (fs_read_binary_cache()->len)
#else
static AETHER_FS_TLS char* s_read_binary_buf = NULL;
static AETHER_FS_TLS int   s_read_binary_len = 0;
#endif

void fs_release_read_binary(void) {
    free(s_read_binary_buf);
    s_read_binary_buf = NULL;
    s_read_binary_len = 0;
}

int fs_try_read_binary(const char* path) {
    fs_release_read_binary();  // drop any previous read
    int len = 0;
    char* buf = fs_read_binary_raw(path, &len);
    if (!buf) return 0;
    s_read_binary_buf = buf;
    s_read_binary_len = len;
    return 1;
}

const char* fs_get_read_binary(void) { return s_read_binary_buf; }
int fs_get_read_binary_length(void)  { return s_read_binary_len; }

// Tuple-returning read_binary — the unified shape that the four-extern
// split-accessor pattern (fs_try_read_binary + fs_get_read_binary +
// fs_get_read_binary_length + fs_release_read_binary) was working
// around. Closes #273.
//
// Returns (bytes, length, err). On success: (AetherString*, len, "").
// On failure: (NULL, 0, "<reason>"). The bytes pointer is a refcounted
// AetherString that owns its payload — no companion release call needed.
//
// The struct shape mirrors the codegen-emitted `_tuple_ptr_int_string`
// typedef from `extern fs_read_binary_tuple(...) -> (ptr, int, string)`.
typedef struct {
    void* _0;          // AetherString* (cast to void* for the tuple ABI)
    int _1;            // length in bytes
    const char* _2;    // "" on success, error message on failure
} _tuple_ptr_int_string;

_tuple_ptr_int_string fs_read_binary_tuple(const char* path) {
    _tuple_ptr_int_string out;
    int len = 0;
    char* buf = fs_read_binary_raw(path, &len);
    if (!buf) {
        // Return an empty AetherString rather than NULL to preserve
        // the historical "" contract on the error path. Callers that
        // pattern-match on `err != ""` see the error first; readers
        // that touch `bytes` get a safe-to-print empty string instead
        // of a null deref.
        out._0 = (void*)string_empty();
        out._1 = 0;
        /* Was the constant "cannot read file" for every cause. Now names the
         * path and the actual reason — see aether_fs_read_fail_message. The
         * pointer is borrowed from TLS and stays valid until this thread's
         * next failed read, which is the same contract the other messages in
         * this tuple already have (they are static literals). */
        out._2 = aether_fs_read_fail_message(path);
        return out;
    }
    AetherString* wrapped = string_new_with_length(buf, (size_t)len);
    /* `buf` came from fs_read_binary_raw via aether_caps_malloc with
     * capacity len + 1 (size + 1 for the trailing NUL). Release it
     * through the matching aether_caps_free so the cap counter
     * decrements — libc free leaks the accounting and leaves
     * aether_caps_used_bytes() climbing by one buffer per call even
     * once string_release lands on the wrapper. */
    aether_caps_free(buf, (size_t)len + 1);
    if (!wrapped) {
        out._0 = (void*)string_empty();
        out._1 = 0;
        out._2 = "allocation failed";
        return out;
    }
    out._0 = (void*)wrapped;
    out._1 = len;
    out._2 = "";
    return out;
}

// ============================================================
// Structured-error pilot (issue #392) for fs.copy/move/realpath/chmod
// ============================================================
//
// Tuple ABI struct mirroring the codegen-emitted typedef from
// `extern fs_copy_raw(...) -> (int, int, string)`. _0 = bytes copied
// (or progress made on partial failure), _1 = AETHER_FS_KIND_*,
// _2 = "" on success or human-readable diagnostic on failure.
typedef struct {
    int _0;            // bytes copied (saturated at INT_MAX)
    int _1;            // AETHER_FS_KIND_*
    const char* _2;    // "" on success, error message on failure
} _tuple_int_int_string;

// Single errno -> kind translation site, used by every pilot
// primitive. Adding a new kind: extend the switch + the macros in
// aether_fs.h + the const block in std/fs/module.ae together.
/* #1378: the raw OS code behind the portable kind. A caller that needs to tell
 * EAGAIN from EWOULDBLOCK, or wants the exact number for a log, cannot get it
 * from the kind alone, which is deliberately coarse and portable. Recorded at
 * the single translation site below so it can never drift from the kind it
 * accompanies. Thread-local, like the stat accessors, so concurrent callers do
 * not read each other's value.
 *
 * The definition moved up to the read-error block above, which also writes it;
 * MinGW rejects a tentative __thread definition, so there can only be one. */

int fs_last_os_error(void) { return s_last_os_error; }

#ifdef _WIN32
/* The Windows paths derive the kind from GetLastError instead of errno, so they
 * never reach aether_fs_errno_to_kind. Without this the raw code would be 0 on
 * Windows while the header promises it on both, which is what the Windows CI
 * caught. */
static void aether_fs_note_os_error(int code) { s_last_os_error = code; }
#endif

static int aether_fs_errno_to_kind(int err) {
    s_last_os_error = err;
    switch (err) {
        case 0:            return AETHER_FS_KIND_OK;
        case ENOENT:       return AETHER_FS_KIND_NOT_FOUND;
#ifdef EACCES
        case EACCES:       return AETHER_FS_KIND_PERMISSION_DENIED;
#endif
#if defined(EPERM) && (!defined(EACCES) || EPERM != EACCES)
        case EPERM:        return AETHER_FS_KIND_PERMISSION_DENIED;
#endif
        case EEXIST:       return AETHER_FS_KIND_EXISTS;
#ifdef EXDEV
        case EXDEV:        return AETHER_FS_KIND_CROSS_DEVICE;
#endif
#ifdef EIO
        case EIO:          return AETHER_FS_KIND_IO;
#endif
        case EINVAL:       return AETHER_FS_KIND_INVALID;
#ifdef ELOOP
        case ELOOP:        return AETHER_FS_KIND_LOOP;
#endif
#ifdef ENAMETOOLONG
        case ENAMETOOLONG: return AETHER_FS_KIND_NAME_TOO_LONG;
#endif
#ifdef ENOSPC
        case ENOSPC:       return AETHER_FS_KIND_NO_SPACE;
#endif
#ifdef EISDIR
        case EISDIR:       return AETHER_FS_KIND_IS_DIR;
#endif
#ifdef ENOTDIR
        case ENOTDIR:      return AETHER_FS_KIND_NOT_DIR;
#endif
#ifdef EROFS
        case EROFS:        return AETHER_FS_KIND_READ_ONLY_FS;
#endif
#ifdef EBUSY
        case EBUSY:        return AETHER_FS_KIND_BUSY;
#endif
#if defined(ETXTBSY) && (!defined(EBUSY) || ETXTBSY != EBUSY)
        case ETXTBSY:      return AETHER_FS_KIND_BUSY;   /* a running program's file */
#endif
#ifdef EFBIG
        case EFBIG:        return AETHER_FS_KIND_FILE_TOO_BIG;
#endif
        default:           return AETHER_FS_KIND_IO;
    }
}

static int aether_fs_saturate_int(long long v) {
    if (v < 0) return 0;
    if (v > (long long)INT_MAX) return INT_MAX;
    return (int)v;
}

static _tuple_int_int_string aether_fs_iks_err(int kind, const char* msg) {
    _tuple_int_int_string out = { 0, kind, msg };
    return out;
}
static _tuple_int_int_string aether_fs_iks_err_partial(long long bytes, int kind, const char* msg) {
    _tuple_int_int_string out = { aether_fs_saturate_int(bytes), kind, msg };
    return out;
}
static _tuple_int_int_string aether_fs_iks_ok(long long bytes) {
    _tuple_int_int_string out = { aether_fs_saturate_int(bytes), aether_fs_errno_to_kind(0), "" };
    return out;
}

#if defined(__linux__) && defined(SYS_copy_file_range)
/* Wrap copy_file_range via syscall(2) so we don't need _GNU_SOURCE
 * across the whole translation unit and don't depend on the libc
 * actually exporting the symbol. Returns the same shape the libc
 * wrapper would: bytes copied (>=0), or -1 with errno set. */
static long long aether_fs_copy_file_range_syscall(int in_fd, int out_fd, size_t len) {
    return (long long)syscall(SYS_copy_file_range,
                              in_fd, (long long*)NULL,
                              out_fd, (long long*)NULL,
                              len, (unsigned int)0);
}
#endif

#ifndef _WIN32
/* Last-tier portable fallback: 8 MiB read/write loop with
 * partial-write resumption + EINTR retry. Returns total bytes
 * written on success, or -1 with errno set on failure. On failure
 * `*out_partial` is set to bytes successfully written so far so the
 * caller can surface progress in the structured-error tuple. */
static long long aether_fs_copy_readwrite(int in_fd, int out_fd, long long* out_partial) {
    enum { BUF_BYTES = 8 * 1024 * 1024 };  // 8 MiB
    /* #462: the copy scratch is a fixed 8 MiB — gate it so a sandboxed
     * plugin spamming fs.copy can't pin large buffers past the cap.
     * Internal/transient: every exit frees through the cap (constant
     * size), so accounting is exactly balanced. */
    char* buf = (char*)aether_caps_malloc((size_t)BUF_BYTES);
    if (!buf) {
        if (out_partial) *out_partial = 0;
        errno = ENOMEM;
        return -1;
    }
    long long total = 0;
    for (;;) {
        ssize_t r;
        do { r = read(in_fd, buf, (size_t)BUF_BYTES); } while (r < 0 && errno == EINTR);
        if (r < 0) {
            int saved = errno;
            aether_caps_free(buf, (size_t)BUF_BYTES);
            if (out_partial) *out_partial = total;
            errno = saved;
            return -1;
        }
        if (r == 0) break;  // EOF
        const char* p = buf;
        ssize_t left = r;
        while (left > 0) {
            ssize_t w;
            do { w = write(out_fd, p, (size_t)left); } while (w < 0 && errno == EINTR);
            if (w < 0) {
                int saved = errno;
                aether_caps_free(buf, (size_t)BUF_BYTES);
                if (out_partial) *out_partial = total;
                errno = saved;
                return -1;
            }
            left -= w;
            p += w;
            total += w;
        }
    }
    aether_caps_free(buf, (size_t)BUF_BYTES);
    if (out_partial) *out_partial = total;
    return total;
}
#endif

/* fs_copy_raw — copy file contents from `src` to `dst`, preserving
 * source mode bits (file owner is NOT changed; that needs CAP_CHOWN
 * and is out of scope). Returns the structured-error tuple
 * (bytes_copied, kind, message). On partial failure `bytes_copied`
 * reflects how far we got before erroring out.
 *
 * Symlink behaviour: follows the source symlink (matches POSIX `cp`
 * without -P). The destination is overwritten if it exists (matches
 * `cp` with no -i / -n). Concurrent copies to the same destination
 * are caller-coordinated — interleaving is POSIX UB and surfaces
 * here as KIND_IO.
 *
 * Performance tiers (best to fallback):
 *   Linux:   copy_file_range(2) via syscall  -> sendfile(2) -> read/write
 *   macOS:   fcopyfile(COPYFILE_DATA)        -> read/write
 *   Other:   read/write
 *   Windows: CopyFileExW (kernel block copy; UTF-8 path conversion)
 */
_tuple_int_int_string fs_copy_raw(const char* src, const char* dst) {
    s_last_os_error = 0;   /* #1378: report only this call's code */
    if (!src || !dst) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    }
    /* On POSIX the opens below check src and dst, and open the files they
     * checked (#3751). */
#ifdef _WIN32
    if (!aether_sandbox_check("fs_read", src)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot read src");
    }
    if (!aether_sandbox_check("fs_write", dst)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot write dst");
    }
#endif
    /* Lexical equality reject — POSIX `cp` also refuses. Doesn't catch
     * the same-file-via-different-paths case; that's the caller's
     * responsibility (would require resolving both via `realpath`,
     * which itself can fail if a parent doesn't exist yet). */
    if (strcmp(src, dst) == 0) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID,
                                 "src and dst are the same path");
    }

#ifdef _WIN32
    /* Windows fast path: kernel-side block copy via CopyFileExW.
     * UTF-8 → UTF-16 conversion required; CopyFileA only handles ANSI
     * code-page paths, which mishandles non-Latin1 filenames. */
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, dst, -1, NULL, 0) <= 0) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "path UTF-8 invalid");
    }
    /* #462: transient UTF-8 → UTF-16 path scratch — alloc'd and freed
     * locally on every path through this function, sized by the
     * (plugin-supplied) path length. Gate it and free through the cap
     * with the exact byte count so accounting balances. Past MAX_PATH
     * each is its long form (fs_win_wide, #3850). */
    size_t wsrc_bytes = 0, wdst_bytes = 0;
    wchar_t* wsrc = fs_win_wide(src, &wsrc_bytes);
    wchar_t* wdst = wsrc ? fs_win_wide(dst, &wdst_bytes) : NULL;
    if (!wsrc || !wdst) {
        if (wsrc) aether_caps_free(wsrc, wsrc_bytes);
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    if (aether_sandbox_levels_here() > 0) {
        /* Inside an enforce block CopyFileExW, which opens both by name
         * again, is not used: src and dst are opened as the checked opens
         * open them (dst emptied only once its final path is verified, and
         * removed again if a swap sent it elsewhere), and the bytes are
         * copied between the two handles (#3751). */
        AetherSandboxStat ss, ds;
        int src_dir = aether_sandbox_stat(src, 0, &ss) == 0 && ss.kind == AETHER_SANDBOX_KIND_DIR;
        int dst_dir = aether_sandbox_stat(dst, 0, &ds) == 0 && ds.kind == AETHER_SANDBOX_KIND_DIR;
        int src_private = src_dir ? 0 : fs_win_dacl_protected(wsrc);
        _tuple_int_int_string res;
        if (src_dir || dst_dir) {
            res = aether_fs_iks_err(AETHER_FS_KIND_IS_DIR, src_dir ? "src is a directory" : "dst is a directory");
        } else {
            FILE* fin = (FILE*)aether_sandbox_fopen(src, "rb");
            if (!fin) {
                res = aether_sandbox_refused()
                    ? aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot read src")
                    : aether_fs_iks_err(aether_fs_errno_to_kind(errno), "open src failed");
            } else {
                FILE* fout = (FILE*)aether_sandbox_fopen(dst, "wb");
                if (!fout) {
                    res = aether_sandbox_refused()
                        ? aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot write dst")
                        : aether_fs_iks_err(aether_fs_errno_to_kind(errno), "open dst failed");
                } else {
                    char buf[65536];
                    long long total = 0;
                    int failed = 0;
                    size_t got;
                    while ((got = fread(buf, 1, sizeof buf, fin)) > 0) {
                        if (fwrite(buf, 1, got, fout) != got) { failed = 1; break; }
                        total += (long long)got;
                    }
                    if (ferror(fin)) failed = 1;
                    if (fclose(fout) != 0) failed = 1;
                    if (failed) {
                        res = aether_fs_iks_err(AETHER_FS_KIND_IO, "copy failed");
                    } else {
                        /* As the copy below: an owner-only source gives an
                         * owner-only copy. */
                        if (src_private) (void)fs_win_apply_mode_acl(wdst, 0600, 0);
                        res = aether_fs_iks_ok(total);
                    }
                }
                fclose(fin);
            }
        }
        aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
        return res;
    }
    /* Pre-flight: classify directories explicitly. CopyFileExW returns
     * ERROR_ACCESS_DENIED when src is a directory or dst is an
     * existing directory, which would surface as KIND_PERMISSION_DENIED
     * — wrong: the POSIX path returns KIND_IS_DIR for the same shape
     * (S_ISDIR check), and callers expect that classification. Use
     * GetFileAttributesW to discriminate before the syscall. */
    DWORD src_attr = GetFileAttributesW(wsrc);
    if (src_attr != INVALID_FILE_ATTRIBUTES &&
        (src_attr & FILE_ATTRIBUTE_DIRECTORY)) {
        aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
        return aether_fs_iks_err(AETHER_FS_KIND_IS_DIR, "src is a directory");
    }
    DWORD dst_attr = GetFileAttributesW(wdst);
    if (dst_attr != INVALID_FILE_ATTRIBUTES &&
        (dst_attr & FILE_ATTRIBUTE_DIRECTORY)) {
        aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
        return aether_fs_iks_err(AETHER_FS_KIND_IS_DIR, "dst is a directory");
    }
    /* The mode bits the POSIX path copies, as Windows keeps them: a source
     * with a protected DACL (chmod 0o600's owner-only) gives an owner-only
     * copy, made so before the bytes go in; another source gives a copy
     * that takes its folder's entries, as a 0o644 chmod would. CopyFileExW
     * gives a new file its folder's DACL and keeps an existing one's, so on
     * its own a copy of a private key landed readable by Users. */
    int src_private = fs_win_dacl_protected(wsrc);
    int dst_created = 0;
    if (src_private) {
        DWORD perr = fs_win_private_dest(wdst, &dst_created);
        if (perr != ERROR_SUCCESS) {
            aether_fs_note_os_error((int)perr);
            if (dst_created) DeleteFileW(wdst);
            aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
            return aether_fs_iks_err(perr == ERROR_ACCESS_DENIED ? AETHER_FS_KIND_PERMISSION_DENIED
                                                                 : AETHER_FS_KIND_IO,
                                     "cannot make the copy of an owner-only file owner-only");
        }
    }
    /* bFailIfExists=FALSE → match POSIX cp: overwrite. */
    BOOL ok = CopyFileExW(wsrc, wdst, NULL, NULL, NULL, 0);
    DWORD win_err = GetLastError();
    aether_fs_note_os_error((int)win_err);
    if (!ok && dst_created) DeleteFileW(wdst);
    /* Not fatal, as the POSIX path's fchmod is not: the bytes are copied,
     * and a copy left owner-only is the narrower outcome. */
    if (ok && !src_private && fs_win_dacl_protected(wdst)) (void)fs_win_apply_mode_acl(wdst, 0644, 0);
    aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
    if (!ok) {
        int kind = AETHER_FS_KIND_IO;
        const char* msg = "CopyFileExW failed";
        switch (win_err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                kind = AETHER_FS_KIND_NOT_FOUND; msg = "src not found"; break;
            case ERROR_ACCESS_DENIED:
                kind = AETHER_FS_KIND_PERMISSION_DENIED; msg = "access denied"; break;
            case ERROR_DISK_FULL:
                kind = AETHER_FS_KIND_NO_SPACE; msg = "disk full"; break;
            case ERROR_ALREADY_EXISTS:
                kind = AETHER_FS_KIND_EXISTS; msg = "destination exists"; break;
        }
        return aether_fs_iks_err(kind, msg);
    }
    /* Windows stat for the size — best-effort (CopyFileExW already
     * succeeded so the file is fully written). */
    struct _stat64 win_st;
    long long bytes = 0;
    if (fs_win_stat64(dst, &win_st) == 0) bytes = (long long)win_st.st_size;
    return aether_fs_iks_ok(bytes);
#else
    /* POSIX path. src is opened first and looked at through its descriptor,
     * so the file checked, the file looked at and the file read are one
     * (aether_sandbox_open, #3751). */
    int in_fd = aether_sandbox_open(src, O_RDONLY | O_CLOEXEC, 0);
    if (in_fd < 0 && aether_sandbox_refused()) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot read src");
    }
    if (in_fd < 0) {
        int kind = aether_fs_errno_to_kind(errno);
        return aether_fs_iks_err(kind, "stat src failed");
    }
    struct stat src_st;
    if (fstat(in_fd, &src_st) != 0) {
        int kind = aether_fs_errno_to_kind(errno);
        close(in_fd);
        return aether_fs_iks_err(kind, "stat src failed");
    }
    if (S_ISDIR(src_st.st_mode)) {
        close(in_fd);
        return aether_fs_iks_err(AETHER_FS_KIND_IS_DIR, "src is a directory");
    }
    /* A directory at dst is not what the caller meant to overwrite: the
     * open fails with EISDIR, which is KIND_IS_DIR. Asked of the open, not
     * of a stat before it, so a dst the sandbox refuses says so first. */
    int out_fd = aether_sandbox_open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                                     (int)(src_st.st_mode & 07777));
    if (out_fd < 0 && aether_sandbox_refused()) {
        close(in_fd);
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot write dst");
    }
    if (out_fd < 0) {
        int err = errno;
        int kind = err == EISDIR ? AETHER_FS_KIND_IS_DIR : aether_fs_errno_to_kind(err);
        close(in_fd);
        return aether_fs_iks_err(kind, err == EISDIR ? "dst is a directory" : "open dst failed");
    }

    long long total = 0;
    long long expected = (long long)src_st.st_size;

#if defined(__linux__) && defined(SYS_copy_file_range)
    /* Tier 1: copy_file_range — kernel-side; reflinks on btrfs/XFS. */
    while (total < expected) {
        size_t want = (size_t)(expected - total);
        long long n = aether_fs_copy_file_range_syscall(in_fd, out_fd, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            /* Fall through to sendfile only on the documented
             * "this filesystem can't" / "kernel doesn't support"
             * errnos. Anything else is a real failure that we
             * surface immediately with the partial count. */
            if (errno == ENOSYS || errno == EINVAL || errno == EXDEV ||
                errno == EOPNOTSUPP || errno == EBADF || errno == ETXTBSY) {
                break;
            }
            int kind = aether_fs_errno_to_kind(errno);
            close(in_fd); close(out_fd);
            return aether_fs_iks_err_partial(total, kind, "copy_file_range failed");
        }
        if (n == 0) break;  /* EOF */
        total += n;
    }
#endif

#if defined(__linux__)
    /* Tier 2: sendfile — older kernels and cross-fs cases that
     * copy_file_range refused. Picks up from the fd offset advanced
     * by tier 1 (both syscalls share the kernel fd-pos invariant). */
    while (total < expected) {
        size_t want = (size_t)(expected - total);
        ssize_t n = sendfile(out_fd, in_fd, NULL, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP) {
                break;  /* fall through to read/write */
            }
            int kind = aether_fs_errno_to_kind(errno);
            close(in_fd); close(out_fd);
            return aether_fs_iks_err_partial(total, kind, "sendfile failed");
        }
        if (n == 0) break;
        total += n;
    }
#elif defined(__APPLE__)
    /* macOS fast path: fcopyfile triggers APFS clone on same-volume
     * copies, kernel-level block copy otherwise. Fully resets fd
     * offsets internally; if it fails we restart with a fresh truncate
     * for the read/write fallback. */
    if (total == 0) {
        copyfile_state_t state = copyfile_state_alloc();
        int rv = (state ? fcopyfile(in_fd, out_fd, state, COPYFILE_DATA) : -1);
        if (state) copyfile_state_free(state);
        if (rv == 0) {
            total = expected;
        } else {
            /* Reset for read/write fallback. */
            (void)lseek(in_fd, 0, SEEK_SET);
            (void)lseek(out_fd, 0, SEEK_SET);
            (void)ftruncate(out_fd, 0);
            total = 0;
        }
    }
#endif

    if (total < expected) {
        /* Tier 3 (or sole tier on platforms that fell through both
         * tier 1 and tier 2): portable read/write with EINTR retry,
         * partial-write resumption, and 8 MiB chunks. */
        long long partial = 0;
        long long rv = aether_fs_copy_readwrite(in_fd, out_fd, &partial);
        if (rv < 0) {
            int kind = aether_fs_errno_to_kind(errno);
            close(in_fd); close(out_fd);
            return aether_fs_iks_err_partial(total + partial, kind, "read/write failed");
        }
        total += rv;
    }

    /* Preserve permission bits. Failure to fchmod is non-fatal —
     * the data copy already succeeded; the caller can chmod
     * separately if they care. */
    (void)fchmod(out_fd, (mode_t)(src_st.st_mode & 07777));

    close(in_fd);
    if (close(out_fd) != 0) {
        /* Some filesystems (NFS) defer write errors until close.
         * Surface as KIND_IO with the bytes-counted-so-far. */
        int kind = aether_fs_errno_to_kind(errno);
        return aether_fs_iks_err_partial(total, kind, "close dst failed");
    }
    return aether_fs_iks_ok(total);
#endif
}

/* fs_move_raw — move file from `src` to `dst` with cross-device
 * fallback. Returns (1, KIND_OK, "") on success or (0, KIND_*, msg)
 * on failure. POSIX rename(2) is atomic on the same filesystem. On
 * cross-device (EXDEV) we fall back to fs_copy_raw + unlink — NOT
 * atomic, but correct. On copy failure during the EXDEV path, src
 * is left in place (no half-move) and the copy's kind is
 * propagated. Windows MoveFileExW with REPLACE_EXISTING +
 * COPY_ALLOWED handles the cross-fs case internally. */
_tuple_int_int_string fs_move_raw(const char* src, const char* dst) {
    s_last_os_error = 0;   /* #1378: report only this call's code */
    if (!src || !dst) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    }
    /* A move takes the names themselves (a symlink is moved, not what it
     * leads to), and on POSIX renames them as checked (#3751). */
    if (!aether_sandbox_check_entry("fs_write", src)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot remove src");
    }
    /* What is moved goes on to be readable at dst: the source is read. */
    if (!aether_sandbox_check_entry("fs_read", src)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot read src");
    }
    if (!aether_sandbox_check_entry("fs_write", dst)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot write dst");
    }
    if (strcmp(src, dst) == 0) {
        /* POSIX rename of a path onto itself is a successful no-op —
         * but POSIX `mv x x` errors out. Match the user-facing tool. */
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID,
                                 "src and dst are the same path");
    }

#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) {
        /* Inside an enforce block: `src` opened (not followed) and verified,
         * and renamed by its handle into the verified directory of `dst`
         * (#3751). Across volumes, as MOVEFILE_COPY_ALLOWED does: a copy
         * and the removal of `src`, each checked. */
        if (aether_sandbox_rename(src, dst) == 0) {
            _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
            return out;
        }
        if (errno != EXDEV) {
            DWORD e = GetLastError();
            aether_fs_note_os_error((int)e);
            return aether_fs_iks_err(aether_sandbox_refused() ? AETHER_FS_KIND_PERMISSION_DENIED
                                                              : aether_fs_errno_to_kind(errno),
                                     aether_sandbox_refused() ? "sandbox: cannot move" : "move failed");
        }
        _tuple_int_int_string copied = fs_copy_raw(src, dst);
        if (copied._1 != AETHER_FS_KIND_OK) return aether_fs_iks_err(copied._1, copied._2);
        if (aether_sandbox_unlink(src) != 0) {
            _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(errno), "moved (copy) but unlink src failed" };
            return out;
        }
        _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
        return out;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, dst, -1, NULL, 0) <= 0) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "path UTF-8 invalid");
    }
    /* #462: transient UTF-8 → UTF-16 path scratch — see fs_copy_raw. */
    size_t wsrc_bytes = 0, wdst_bytes = 0;
    wchar_t* wsrc = fs_win_wide(src, &wsrc_bytes);
    wchar_t* wdst = wsrc ? fs_win_wide(dst, &wdst_bytes) : NULL;
    if (!wsrc || !wdst) {
        if (wsrc) aether_caps_free(wsrc, wsrc_bytes);
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    BOOL ok = MoveFileExW(wsrc, wdst,
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    DWORD win_err = GetLastError();
    aether_fs_note_os_error((int)win_err);
    aether_caps_free(wsrc, wsrc_bytes); aether_caps_free(wdst, wdst_bytes);
    if (!ok) {
        int kind = AETHER_FS_KIND_IO;
        const char* msg = "MoveFileExW failed";
        switch (win_err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                kind = AETHER_FS_KIND_NOT_FOUND; msg = "src not found"; break;
            case ERROR_ACCESS_DENIED:
                kind = AETHER_FS_KIND_PERMISSION_DENIED; msg = "access denied"; break;
            case ERROR_DISK_FULL:
                kind = AETHER_FS_KIND_NO_SPACE; msg = "disk full"; break;
        }
        return aether_fs_iks_err(kind, msg);
    }
    _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
    return out;
#else
    if (aether_sandbox_rename(src, dst) == 0) {
        _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
        return out;
    }
    int saved = errno;
    if (saved != EXDEV) {
        int kind = aether_fs_errno_to_kind(saved);
        return aether_fs_iks_err(kind, "rename failed");
    }
    /* Cross-device fallback: copy + unlink. fs_copy_raw refuses to
     * copy directories, so cross-device directory moves surface as
     * KIND_IS_DIR with a clear message — documented limitation. */
    _tuple_int_int_string copy_result = fs_copy_raw(src, dst);
    if (copy_result._1 != AETHER_FS_KIND_OK) {
        /* Don't try to roll back a partial dst — the destination is
         * the caller's territory, removing it could surprise them.
         * Surface the copy's kind so the caller knows what failed. */
        return aether_fs_iks_err(copy_result._1, copy_result._2);
    }
    if (aether_sandbox_unlink(src) != 0) {
        /* Data is now in dst (good) but src is still there (bad).
         * Half-move state. Surface as KIND_IO with a clear message;
         * caller may want to retry the unlink or accept the duplicate. */
        int kind = aether_fs_errno_to_kind(errno);
        _tuple_int_int_string out = { 1, kind, "moved (copy) but unlink src failed" };
        return out;
    }
    _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
    return out;
#endif
}

/* Tuple ABI for (string, int, string) returns. _0 is a counted
 * resolved-path string the caller (Aether runtime) takes ownership of;
 * _1 is the kind; _2 is a string literal — never freed. Mirrors the
 * shape used by std/os/aether_os.c's _tuple_string_int_string. */
typedef struct {
    const char* _0;    // resolved path (counted, runtime owns), empty on failure
    int _1;            // AETHER_FS_KIND_*
    const char* _2;    // "" on success, error message on failure
} _tuple_string_int_string;

/* The extern is annotated `(string @heap, int, string)`, so position 0
 * is released by the caller on every path: an error returns a fresh
 * empty string, never a literal. */
static _tuple_string_int_string aether_fs_sks_err(int kind, const char* msg) {
    _tuple_string_int_string out = { (const char*)string_empty(), kind, msg };
    return out;
}
static _tuple_string_int_string aether_fs_sks_ok(AetherString* resolved) {
    _tuple_string_int_string out = { (const char*)resolved, aether_fs_errno_to_kind(0), "" };
    return out;
}

/* fs_realpath_raw — canonicalise `path` via the OS resolver. Follows
 * every symlink along the way and removes . / .. components.
 * POSIX: realpath(path, NULL) allocates a fresh buffer (POSIX.1-2008
 * extension; available in glibc 2.3+, every modern BSD, macOS).
 * Windows: GetFinalPathNameByHandleW after CreateFileW with
 * FILE_FLAG_BACKUP_SEMANTICS so it works on directories. It answers in
 * the \\?\ namespace; that prefix is taken back off so the caller gets
 * the path as the OS spells it (backslashes, drive letter upper-cased):
 * \\?\D:\p → D:\p and \\?\UNC\server\share\p → \\server\share\p. */
_tuple_string_int_string fs_realpath_raw(const char* path) {
    s_last_os_error = 0;   /* #1378: report only this call's code */
    if (!path) {
        return aether_fs_sks_err(AETHER_FS_KIND_INVALID, "null path");
    }
    if (!aether_sandbox_check("fs_read", path)) {
        return aether_fs_sks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot read path");
    }

#ifdef _WIN32
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0) <= 0) {
        return aether_fs_sks_err(AETHER_FS_KIND_INVALID, "path UTF-8 invalid");
    }
    /* #462: transient UTF-8 → UTF-16 path scratch — alloc'd and freed
     * locally, sized by the (plugin-supplied) path length; past MAX_PATH
     * its long form (fs_win_wide, #3850). */
    size_t wpath_bytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wpath_bytes);
    if (!wpath) {
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    HANDLE h = CreateFileW(wpath, 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    aether_caps_free(wpath, wpath_bytes);
    /* The path answered is the final path of this handle: inside an enforce
     * block it must be the file the check saw (#3751). */
    if (h != INVALID_HANDLE_VALUE && !aether_sandbox_win_handle_ok(h, path, 0, AETHER_ACCESS_READ)) {
        CloseHandle(h);
        return aether_fs_sks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot read path");
    }
    if (h == INVALID_HANDLE_VALUE) {
        DWORD win_err = GetLastError();
        aether_fs_note_os_error((int)win_err);
        int kind = AETHER_FS_KIND_IO;
        const char* msg = "realpath failed";
        switch (win_err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                kind = AETHER_FS_KIND_NOT_FOUND; msg = "path not found"; break;
            case ERROR_ACCESS_DENIED:
                kind = AETHER_FS_KIND_PERMISSION_DENIED; msg = "access denied"; break;
            case ERROR_FILENAME_EXCED_RANGE:
                kind = AETHER_FS_KIND_NAME_TOO_LONG; msg = "name too long"; break;
            case ERROR_CANT_RESOLVE_FILENAME:
                kind = AETHER_FS_KIND_LOOP; msg = "symlink cycle"; break;
        }
        return aether_fs_sks_err(kind, msg);
    }
    /* GetFinalPathNameByHandleW: first call with cb=0 returns required size. */
    DWORD need = aether_win_final_path(h, NULL, 0);   /* past MAX_PATH on Wine too, #3850 */
    if (need == 0) {
        CloseHandle(h);
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "GetFinalPathNameByHandleW failed");
    }
    /* #462: transient wide-char result buffer — freed locally on every
     * path; only the UTF-8 conversion below escapes. */
    size_t wresult_bytes = (size_t)need * sizeof(wchar_t);
    wchar_t* wresult = (wchar_t*)aether_caps_malloc(wresult_bytes);
    if (!wresult) {
        CloseHandle(h);
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    DWORD got = aether_win_final_path(h, wresult, need);
    CloseHandle(h);
    if (got == 0 || got >= need) {
        aether_caps_free(wresult, wresult_bytes);
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "GetFinalPathNameByHandleW size race");
    }
    /* Take the \\?\ namespace prefix back off. A UNC path comes back as
     * \\?\UNC\server\share\...; only "\\?\UNC" is prefix, and the
     * backslash after it is one of the two that spell a UNC root; the
     * other is written over the "C". */
    const wchar_t* wstart = wresult;
    if (wcsncmp(wresult, L"\\\\?\\UNC\\", 8) == 0) {
        wresult[6] = L'\\';
        wstart = wresult + 6;
    } else if (wcsncmp(wresult, L"\\\\?\\", 4) == 0) {
        wstart = wresult + 4;
    }
    int u8_len = WideCharToMultiByte(CP_UTF8, 0, wstart, -1, NULL, 0, NULL, NULL);
    if (u8_len <= 0) {
        aether_caps_free(wresult, wresult_bytes);
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "UTF-16 → UTF-8 failed");
    }
    /* u8_len counts the terminator, which string_alloc_inline writes. */
    AetherString* u8 = string_alloc_inline((size_t)u8_len - 1);
    if (!u8) {
        aether_caps_free(wresult, wresult_bytes);
        return aether_fs_sks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    WideCharToMultiByte(CP_UTF8, 0, wstart, -1, u8->data, u8_len, NULL, NULL);
    aether_caps_free(wresult, wresult_bytes);
    return aether_fs_sks_ok(u8);
#else
    char* resolved = NULL;
    if (aether_sandbox_levels_here() > 0) {
        /* Inside an enforce block: the resolution the check matched, once a
         * lookup from its anchor finds something there (#3751). */
        char rbuf[4096];
        if (aether_sandbox_realpath(path, rbuf, sizeof rbuf) == 0) resolved = strdup(rbuf);
        else if (aether_sandbox_refused())
            return aether_fs_sks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot read path");
    } else {
        resolved = realpath(path, NULL);
    }
    if (!resolved) {
        int kind = aether_fs_errno_to_kind(errno);
        const char* msg = "realpath failed";
        if (kind == AETHER_FS_KIND_NOT_FOUND) msg = "path not found";
        else if (kind == AETHER_FS_KIND_LOOP) msg = "symlink cycle";
        else if (kind == AETHER_FS_KIND_NAME_TOO_LONG) msg = "name too long";
        else if (kind == AETHER_FS_KIND_NOT_DIR) msg = "non-directory in path";
        else if (kind == AETHER_FS_KIND_PERMISSION_DENIED) msg = "access denied";
        return aether_fs_sks_err(kind, msg);
    }
    AetherString* out = string_new(resolved);
    free(resolved);
    if (!out) return aether_fs_sks_err(AETHER_FS_KIND_IO, "allocation failed");
    return aether_fs_sks_ok(out);
#endif
}

/* fs_chmod_raw — change permission bits on `path`. POSIX chmod(2)
 * follows symlinks (matches what a shell `chmod` does). Windows has
 * no concept of POSIX mode bits at the filesystem layer, so two
 * things are emulated there: the read-only attribute is toggled by
 * 0o200 (as Python's `os.chmod` does), and a mode with no group or
 * other bit (0o600, 0o700, 0o400) gives the object an owner-only
 * DACL, while a mode with any of them puts back what the folder
 * grants (see fs_win_apply_mode_acl). The execute and the remaining
 * owner bits mean nothing there. Returns (1, KIND_OK, "") on success
 * or (0, KIND_*, msg) on failure. */
#ifdef _WIN32
/* chmod by name, with no enforce block in force: nothing a check saw can be
 * swapped out from under it then, so it is the call it always was. Through a
 * handle it asked for rights some file systems refuse where the by-name calls
 * work (Wine refused WRITE_DAC on a plain file). */
static _tuple_int_int_string fs_chmod_win_by_name(const char* path, int mode) {
    if (!aether_sandbox_check("fs_write", path)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot chmod path");
    }
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0) <= 0) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "path UTF-8 invalid");
    }
    size_t wpath_bytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wpath_bytes);   /* #3850 */
    if (!wpath) {
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "allocation failed");
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        aether_caps_free(wpath, wpath_bytes);
        DWORD win_err = GetLastError();
        aether_fs_note_os_error((int)win_err);
        int kind = AETHER_FS_KIND_IO;
        const char* msg = "chmod failed";
        switch (win_err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                kind = AETHER_FS_KIND_NOT_FOUND; msg = "path not found"; break;
            case ERROR_ACCESS_DENIED:
                kind = AETHER_FS_KIND_PERMISSION_DENIED; msg = "access denied"; break;
        }
        return aether_fs_iks_err(kind, msg);
    }
    DWORD acl_err = fs_win_apply_mode_acl(wpath, mode, (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (acl_err != ERROR_SUCCESS) {
        int unsupported = acl_err == ERROR_NOT_SUPPORTED || acl_err == ERROR_INVALID_FUNCTION;
        if (!unsupported || (mode & 077) == 0) {
            aether_caps_free(wpath, wpath_bytes);
            aether_fs_note_os_error((int)acl_err);
            if (acl_err == ERROR_ACCESS_DENIED) {
                return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "access denied");
            }
            return aether_fs_iks_err(AETHER_FS_KIND_IO,
                                     unsupported ? "owner-only permissions not supported on this volume"
                                                 : "chmod failed");
        }
    }
    if (mode & 0200) {
        attrs &= ~FILE_ATTRIBUTE_READONLY;
    } else {
        attrs |= FILE_ATTRIBUTE_READONLY;
    }
    BOOL ok = SetFileAttributesW(wpath, attrs);
    aether_caps_free(wpath, wpath_bytes);
    if (!ok) {
        DWORD win_err = GetLastError();
        aether_fs_note_os_error((int)win_err);
        if (win_err == ERROR_ACCESS_DENIED) {
            return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "access denied");
        }
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "chmod failed");
    }
    _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
    return out;
}
#endif

_tuple_int_int_string fs_chmod_raw(const char* path, int mode) {
    s_last_os_error = 0;   /* #1378: report only this call's code */
    if (!path) {
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    }
#ifdef _WIN32
    if (aether_sandbox_levels_here() == 0) return fs_chmod_win_by_name(path, mode);
    /* The file is opened once (following a link, as POSIX chmod does) and
     * verified, and both the DACL and the read-only attribute are changed
     * through that handle: changed by name, a junction swapped in after the
     * check sent them to whatever it pointed at (#3751). It asks for the
     * rights to read and change the DACL too, and without them where they
     * are not had: a chmod that changes no DACL never needed them, and one
     * that does fails at SetSecurityInfo with ACCESS_DENIED, as it did by
     * name. */
    static const DWORD chmod_rights[3] = {
        READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        READ_CONTROL | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
    };
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int r = 0; r < 3; r++) {
        h = (HANDLE)aether_sandbox_win_open(path, chmod_rights[r], 0, 0, AETHER_ACCESS_WRITE);
        if (h != INVALID_HANDLE_VALUE || aether_sandbox_refused() || GetLastError() != ERROR_ACCESS_DENIED)
            break;
    }
    if (h == INVALID_HANDLE_VALUE) {
        if (aether_sandbox_refused()) {
            return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                     "sandbox: cannot chmod path");
        }
        DWORD win_err = GetLastError();
        aether_fs_note_os_error((int)win_err);
        int kind = AETHER_FS_KIND_IO;
        const char* msg = "chmod failed";
        switch (win_err) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                kind = AETHER_FS_KIND_NOT_FOUND; msg = "path not found"; break;
            case ERROR_ACCESS_DENIED:
                kind = AETHER_FS_KIND_PERMISSION_DENIED; msg = "access denied"; break;
        }
        return aether_fs_iks_err(kind, msg);
    }
    FILE_BASIC_INFO bi;
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof bi)) {
        DWORD win_err = GetLastError();
        CloseHandle(h);
        aether_fs_note_os_error((int)win_err);
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "chmod failed");
    }
    DWORD attrs = bi.FileAttributes;
    /* Group/other bits: none means owner-only, made true with a DACL (see
     * fs_win_apply_mode_acl). A volume with no ACLs (FAT, exFAT) cannot keep
     * a file private, and saying so beats a silent success the caller would
     * take for privacy; it only matters when privacy was asked for. */
    DWORD acl_err = fs_win_apply_mode_acl_handle(h, mode, (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (acl_err != ERROR_SUCCESS) {
        int unsupported = acl_err == ERROR_NOT_SUPPORTED || acl_err == ERROR_INVALID_FUNCTION;
        if (!unsupported || (mode & 077) == 0) {
            CloseHandle(h);
            aether_fs_note_os_error((int)acl_err);
            if (acl_err == ERROR_ACCESS_DENIED) {
                return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "access denied");
            }
            return aether_fs_iks_err(AETHER_FS_KIND_IO,
                                     unsupported ? "owner-only permissions not supported on this volume"
                                                 : "chmod failed");
        }
    }
    /* Owner-write (0o200) sets clear; all other owner bits ignored. */
    if (mode & 0200) {
        attrs &= ~FILE_ATTRIBUTE_READONLY;
    } else {
        attrs |= FILE_ATTRIBUTE_READONLY;
    }
    /* The bits SetFileAttributesW sets (FILE_ATTRIBUTE_VALID_SET_FLAGS);
     * none at all is FILE_ATTRIBUTE_NORMAL. Zero times leave them as they
     * are. */
    FILE_BASIC_INFO nb;
    memset(&nb, 0, sizeof nb);
    nb.FileAttributes = attrs & 0x31a7;
    if (nb.FileAttributes == 0) nb.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    BOOL ok = SetFileInformationByHandle(h, FileBasicInfo, &nb, sizeof nb);
    DWORD set_err = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(h);
    if (!ok) {
        aether_fs_note_os_error((int)set_err);
        if (set_err == ERROR_ACCESS_DENIED) {
            return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "access denied");
        }
        return aether_fs_iks_err(AETHER_FS_KIND_IO, "chmod failed");
    }
    _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
    return out;
#else
    mode_t bits = (mode_t)(mode & 07777);
    /* The file checked is the file changed (#3751). */
    int rc = aether_sandbox_chmod(path, (int)bits);
#ifdef EFTYPE
    /* FreeBSD (and the other BSDs) refuse the sticky bit on a
     * non-directory for a non-root caller with EFTYPE; Linux and
     * macOS accept it and ignore it. The bit means nothing on a file,
     * so drop it and set the rest, as the other platforms do. */
    if (rc != 0 && errno == EFTYPE && (bits & S_ISVTX)) {
        rc = aether_sandbox_chmod(path, (int)(bits & (mode_t)~S_ISVTX));
    }
#endif
    if (rc != 0) {
        if (aether_sandbox_refused())
            return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot chmod path");
        int kind = aether_fs_errno_to_kind(errno);
        return aether_fs_iks_err(kind, "chmod failed");
    }
    _tuple_int_int_string out = { 1, aether_fs_errno_to_kind(0), "" };
    return out;
#endif
}

/* What a failed kind-reporting primitive says, as a static literal. */
static const char* aether_fs_kind_text(int kind) {
    switch (kind) {
        case AETHER_FS_KIND_NOT_FOUND:         return "not found";
        case AETHER_FS_KIND_PERMISSION_DENIED: return "permission denied";
        case AETHER_FS_KIND_EXISTS:            return "already exists";
        case AETHER_FS_KIND_CROSS_DEVICE:      return "across filesystems";
        case AETHER_FS_KIND_INVALID:           return "invalid argument";
        case AETHER_FS_KIND_LOOP:              return "symlink loop";
        case AETHER_FS_KIND_NAME_TOO_LONG:     return "name too long";
        case AETHER_FS_KIND_NO_SPACE:          return "no space left";
        case AETHER_FS_KIND_IS_DIR:            return "is a directory";
        case AETHER_FS_KIND_NOT_DIR:           return "a path component is not a directory";
        case AETHER_FS_KIND_READ_ONLY_FS:      return "read-only file system";
        case AETHER_FS_KIND_BUSY:              return "in use";
        case AETHER_FS_KIND_FILE_TOO_BIG:      return "file too big";
        default:                               return "I/O error";
    }
}

/* fs_unlink_raw — remove a file or symlink, never a directory. Returns
 * (1, KIND_OK, "") or (0, KIND_*, msg); a directory is KIND_IS_DIR. */
_tuple_int_int_string fs_unlink_raw(const char* path) {
    s_last_os_error = 0;   /* #1378: report only this call's code */
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    /* The name itself is checked (a symlink is removed, not what it leads
     * to), and on POSIX removed as checked (#3751). */
#ifdef _WIN32
    if (!aether_sandbox_check_entry("fs_write", path)) {
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot unlink path");
    }
#endif
    int kind = fs_unlink_os(path);
    if (kind != AETHER_FS_KIND_OK && aether_sandbox_refused())
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot unlink path");
    if (kind != AETHER_FS_KIND_OK) return aether_fs_iks_err(kind, aether_fs_kind_text(kind));
    _tuple_int_int_string out = { 1, AETHER_FS_KIND_OK, "" };
    return out;
}

/* dir_create_mode_raw — mkdir with an explicit mode, masked with 0777 so a
 * caller cannot set bits the kernel would reinterpret. Creating a private
 * directory (0700) this way has no mkdir-then-chmod race. Windows has no
 * mode bits: a mode with no group or other bit creates the directory with
 * the owner-only DACL fs_chmod_raw describes, in the same CreateDirectoryW
 * call, so it is never visible with its folder's broader entries; any other
 * mode inherits the folder's. Returns (1, KIND_OK, "") or (0, KIND_*, msg). */
_tuple_int_int_string dir_create_mode_raw(const char* path, int mode) {
    s_last_os_error = 0;
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
#ifdef _WIN32
    if (!aether_sandbox_check_entry("fs_write", path)) {   /* #3743 */
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED,
                                 "sandbox: cannot create directory");
    }
#endif
    /* On POSIX the new name is checked, and made as checked (#3751). */
    int kind = dir_create_mode_os(path, mode);
    if (kind != AETHER_FS_KIND_OK && aether_sandbox_refused())
        return aether_fs_iks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot create directory");
    if (kind != AETHER_FS_KIND_OK) return aether_fs_iks_err(kind, aether_fs_kind_text(kind));
    _tuple_int_int_string out = { 1, AETHER_FS_KIND_OK, "" };
    return out;
}

// Path operations
char* path_join(const char* path1, const char* path2) {
    if (!path1 || !path2) return NULL;

    size_t len1 = strlen(path1);
    size_t len2 = strlen(path2);

    // Always use '/' — it works on all platforms (Windows C stdlib accepts '/')
    // and keeps paths consistent with Aether's module system.
    char sep = '/';

    int needs_sep = (len1 > 0 && path1[len1-1] != '/' && path1[len1-1] != '\\');
    size_t total = len1 + len2 + (needs_sep ? 1 : 0);

    AetherString* result = string_alloc_inline(total);
    if (!result) return NULL;
    memcpy(result->data, path1, len1);
    if (needs_sep) result->data[len1] = sep;
    memcpy(result->data + len1 + (needs_sep ? 1 : 0), path2, len2);

    return (char*)result;
}

/* The last separator in `path`, or NULL. A backslash is one on Windows only:
 * on a Unix it is an ordinary letter of a name, and `a\b.txt` is one file. */
static const char* path_last_sep(const char* path) {
    const char* last = strrchr(path, '/');
#ifdef _WIN32
    const char* back = strrchr(path, '\\');
    if (back && (!last || back > last)) last = back;
#endif
    return last;
}

char* path_dirname(const char* path) {
    if (!path) return NULL;

    const char* last_sep = path_last_sep(path);
    if (!last_sep) {
        return (char*)string_new_with_length(".", 1);
    }

    size_t len = last_sep - path;
    if (len == 0) len = 1;  // Root directory
#ifdef _WIN32
    /* `C:/a`'s folder is the drive's root, `C:/`. Cut at the separator it is
     * `C:`, which Windows reads as the current folder on drive C. */
    if (len == 2 && path[1] == ':' &&
        ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')))
        len = 3;
#endif

    return (char*)string_new_with_length(path, len);
}

char* path_basename(const char* path) {
    if (!path) return NULL;

    const char* last_sep = path_last_sep(path);
    const char* base = last_sep ? last_sep + 1 : path;
    return (char*)string_new(base);
}

char* path_extension(const char* path) {
    if (!path) return NULL;

    const char* last_dot = strrchr(path, '.');
    const char* last_sep = path_last_sep(path);

    if (!last_dot || (last_sep && last_dot < last_sep)) {
        return (char*)string_empty();
    }

    return (char*)string_new(last_dot);
}

int path_is_absolute(const char* path) {
    if (!path || path[0] == '\0') return 0;

    // Unix-style absolute: /path (works on all platforms)
    if (path[0] == '/') return 1;

    #ifdef _WIN32
    // Windows: C:\ or C:/ or \\server\share
    if ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) {
        if (path[1] && path[1] == ':' && path[2] && (path[2] == '\\' || path[2] == '/')) {
            return 1;
        }
    }
    if (path[0] == '\\' && path[1] && path[1] == '\\') return 1;
    #endif

    return 0;
}

/* #1369: the platform path separator as a static string ("/" on POSIX, "\\"
 * on Windows). Returned as a plain const char* literal — no allocation, no
 * free. Lets callers stop hardcoding "/" in path concatenation. */
const char* path_separator(void) {
#ifdef _WIN32
    return "\\";
#else
    return "/";
#endif
}

/* #3890: the separator between entries of a PATH-style list (PATH,
 * SSL_CERT_DIR): ":" on POSIX, ";" on Windows, where ":" follows the drive
 * letter. Decided here rather than by a `when target.os` in Aether, so the C
 * aetherc emits for a stdlib module is the same for every target. */
const char* path_list_separator(void) {
#ifdef _WIN32
    return ";";
#else
    return ":";
#endif
}

/* #1369: on POSIX a backslash is an ordinary filename byte and must never
 * split a segment. Only Windows accepts both. */
static int path_is_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

/* The separator these helpers EMIT. Always '/', including on Windows, which
 * accepts it everywhere: the cleaned form feeds globs, import paths and
 * existing callers that compare against '/'. Only the INPUT side is
 * platform-dependent (path_is_sep), which is what #1369 actually needed. */
#define PATH_SEP_CHAR '/'

/* Bytes at the head of `p` naming a volume rather than a path segment: 2 for
 * "C:", the whole "\\server\share" for a UNC path, 0 otherwise (always 0 on
 * POSIX). The prefix survives normalisation verbatim. */
static size_t path_volume_len(const char* p, size_t n) {
#ifdef _WIN32
    if (n >= 2 && p[1] == ':' &&
        ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z'))) {
        return 2;
    }
    if (n >= 2 && path_is_sep(p[0]) && path_is_sep(p[1])) {
        size_t i = 2;
        size_t server_start = i;
        while (i < n && !path_is_sep(p[i])) i++;          /* server */
        if (i == server_start || i >= n) return 0;        /* no server */
        i++;
        size_t share_start = i;
        while (i < n && !path_is_sep(p[i])) i++;          /* share  */
        /* Both components must be non-empty. Otherwise this is just a path
         * with a doubled leading separator ("//x//y/"), which collapses like
         * any other run of separators rather than naming a volume. */
        if (i == share_start) return 0;
        return i;
    }
#else
    (void)p; (void)n;
#endif
    return 0;
}

/* Windows filesystems are case-insensitive, so a byte-exact containment test
 * would reject a legitimate "c:\base\f" under "C:\Base". Separators compare
 * equal to each other for the same reason. */
static int path_chars_equal(char a, char b) {
#ifdef _WIN32
    if (path_is_sep(a) && path_is_sep(b)) return 1;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
#endif
    return a == b;
}

static int path_span_equal(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!path_chars_equal(a[i], b[i])) return 0;
    }
    return 1;
}

/* #462: strdup through the capability allocator. The matching free in
 * dir_list_free recomputes strlen(name)+1, which equals this size, so
 * the accounting balances exactly. NULL-safe. */
static char* fs_caps_strdup(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char* p = (char*)aether_caps_malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* #966: map readdir's d_type to fs_stat_raw's kind encoding
 * (1 file / 2 dir / 3 symlink / 4 other), 0 when the FS doesn't report
 * one (DT_UNKNOWN) so the caller stats only those. */
#ifndef _WIN32
static int fs_dtype_to_kind(unsigned char dt) {
#ifdef DT_DIR
    switch (dt) {
        case DT_REG:  return FS_STAT_KIND_FILE;
        case DT_DIR:  return FS_STAT_KIND_DIR;
        case DT_LNK:  return FS_STAT_KIND_SYMLINK;
        case DT_SOCK: return FS_STAT_KIND_SOCKET;  /* #1368 */
        case DT_FIFO: return FS_STAT_KIND_FIFO;    /* #1368 */
        case DT_CHR:
        case DT_BLK:  return FS_STAT_KIND_DEVICE;  /* #1368 */
        default:      return 0;   /* DT_UNKNOWN or unrecognised */
    }
#else
    (void)dt;
    return 0;   /* platform lacks d_type; caller falls back to stat */
#endif
}
#else
/* #966: same mapping from Windows' dwFileAttributes. */
static int fs_winattr_to_kind(DWORD attr) {
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return FS_STAT_KIND_SYMLINK;
    if (attr & FILE_ATTRIBUTE_DIRECTORY)     return FS_STAT_KIND_DIR;
    return FS_STAT_KIND_FILE;
}
#endif

// Directory listing
/* Every failure is NULL, with its cause recorded as a failed read's is
 * (aether_fs_read_fail_set), so dir_list_error() can say what it was. A
 * directory that could not be opened (missing, not a directory, permission
 * denied, refused by the sandbox) used to be an empty list with no error. */
DirList* dir_list_raw(const char* path) {
    aether_fs_read_fail_reset();
    if (!path) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_INVALID, 0);
        return NULL;
    }
    /* Listing reads the directory: fs_read on it, as fs.walk checks its
     * root (#3743). A refusal is NULL with AETHER_FS_READ_FAIL_SANDBOX.
     * `open_err` keeps the open's errno past the allocation below. */
    int open_err = 0;
#ifdef _WIN32
    /* Inside an enforce block the directory listed is the one checked: a
     * handle opened and verified, listed by NtQueryDirectoryFile (#3751).
     * FindFirstFileA by name listed whatever a junction swapped in after
     * the check pointed at. */
    void* wdir = NULL;
    int verified = 0;   /* in a block: listed through the handle or not at all */
    if (aether_sandbox_levels_here() > 0) {
        errno = 0;
        wdir = aether_sandbox_win_opendir(path, NULL);
        if (!wdir && aether_sandbox_refused()) {
            aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SANDBOX, 0);
            return NULL;
        }
        if (!wdir) open_err = errno ? errno : EIO;
        verified = 1;
    } else if (!aether_sandbox_check("fs_read", path)) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SANDBOX, 0);
        return NULL;
    }
#else
    /* On POSIX the directory listed is the one checked (#3751). */
    errno = 0;
    DIR* dir = (DIR*)aether_sandbox_opendir(path);
    if (!dir && aether_sandbox_refused()) {
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_SANDBOX, 0);
        return NULL;
    }
    if (!dir) open_err = errno ? errno : EIO;
#endif

    /* #462: a directory with many entries is an unbounded surface — a
     * sandboxed plugin can list a huge tree. Gate the DirList struct,
     * the entries array, and every entry name through the cap. */
    DirList* list = (DirList*)aether_caps_malloc(sizeof(DirList));
    if (!list) {
#ifndef _WIN32
        if (dir) closedir(dir);
#else
        aether_sandbox_win_closedir(wdir);
#endif
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_ALLOC, 0);
        return NULL;
    }
    list->entries = NULL;
    list->count = 0;
    list->capacity = 0;
    list->kinds = NULL;   /* #966 */

    #ifdef _WIN32
    WIN32_FIND_DATAA find_data;
    HANDLE hFind = INVALID_HANDLE_VALUE;
    int find_wide = 0;
    if (!wdir && verified) {
        /* The verified open failed (missing, not a directory, denied):
         * an error, as FindFirstFileA's failure is below. */
        aether_caps_free(list, sizeof(DirList));
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_OPEN, open_err);
        return NULL;
    }
    if (!wdir) {
        /* A directory past MAX_PATH through its long form (#3850). */
        hFind = fs_win_find_in(path, &find_data, &find_wide);
        if (hFind == INVALID_HANDLE_VALUE) {
            DWORD werr = GetLastError();
            /* No entry at all: an empty drive root, which has no "." either. */
            if (werr == ERROR_FILE_NOT_FOUND || werr == ERROR_NO_MORE_FILES) return list;
            int err;
            switch (werr) {
                case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: err = ENOENT; break;
                case ERROR_DIRECTORY: err = ENOTDIR; break;
                case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: err = EACCES; break;
                case ERROR_FILENAME_EXCED_RANGE: err = ENAMETOOLONG; break;
                default: err = EIO; break;
            }
            aether_caps_free(list, sizeof(DirList));
            aether_fs_read_fail_set(AETHER_FS_READ_FAIL_OPEN, err);
            return NULL;
        }
    }

    // Capacity-doubling growth for the entries array. Without it every
    // readdir step reallocated + memcpy'd the whole list, turning an
    // N-entry directory into O(N^2) work.
    int cap = 0;
    char wname[MAX_PATH * 4];
    for (int more = 1; more; more = wdir ? 1 : fs_win_find_next(hFind, &find_data, find_wide)) {
        const char* entry_name = find_data.cFileName;
        DWORD entry_attrs = 0;
        if (wdir) {
            unsigned long wattrs = 0;
            if (aether_sandbox_win_readdir(wdir, wname, sizeof wname, &wattrs) <= 0) break;
            entry_name = wname;
            entry_attrs = (DWORD)wattrs;
        } else {
            entry_attrs = find_data.dwFileAttributes;
        }
        if (strcmp(entry_name, ".") != 0 &&
            strcmp(entry_name, "..") != 0) {
            if (list->count >= cap) {
                int new_cap = cap ? cap * 2 : 16;
                char** new_entries = (char**)aether_caps_realloc(
                    list->entries, (size_t)cap * sizeof(char*),
                    (size_t)new_cap * sizeof(char*));
                if (!new_entries) break;
                list->entries = new_entries;
                /* #966: grow the parallel kinds array in lock-step. */
                int* new_kinds = (int*)aether_caps_realloc(
                    list->kinds, (size_t)cap * sizeof(int),
                    (size_t)new_cap * sizeof(int));
                if (!new_kinds) break;
                list->kinds = new_kinds;
                cap = new_cap;
                list->capacity = new_cap;
            }
            char* name_copy = fs_caps_strdup(entry_name);
            if (!name_copy) break;
            list->kinds[list->count] =                                   /* #966 */
                fs_winattr_to_kind(entry_attrs);
            list->entries[list->count++] = name_copy;
        }
    }

    if (wdir) aether_sandbox_win_closedir(wdir);
    else FindClose(hFind);
    #else
    if (!dir) {
        aether_caps_free(list, sizeof(DirList));
        aether_fs_read_fail_set(AETHER_FS_READ_FAIL_OPEN, open_err);
        return NULL;
    }

    int cap = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
            if (list->count >= cap) {
                int new_cap = cap ? cap * 2 : 16;
                char** new_entries = (char**)aether_caps_realloc(
                    list->entries, (size_t)cap * sizeof(char*),
                    (size_t)new_cap * sizeof(char*));
                if (!new_entries) break;
                list->entries = new_entries;
                /* #966: grow the parallel kinds array in lock-step. */
                int* new_kinds = (int*)aether_caps_realloc(
                    list->kinds, (size_t)cap * sizeof(int),
                    (size_t)new_cap * sizeof(int));
                if (!new_kinds) break;
                list->kinds = new_kinds;
                cap = new_cap;
                list->capacity = new_cap;
            }
            char* name_copy = fs_caps_strdup(entry->d_name);
            if (!name_copy) break;
            list->kinds[list->count] = fs_dtype_to_kind(entry->d_type);  /* #966 */
            list->entries[list->count++] = name_copy;
        }
    }

    closedir(dir);
    #endif

    return list;
}

int dir_list_count(DirList* list) {
    return list ? list->count : 0;
}

const char* dir_list_get(DirList* list, int index) {
    if (!list || index < 0 || index >= list->count) return NULL;
    return list->entries[index];
}

/* #966: file kind of entry `index`, from readdir's d_type. Out-of-range
 * or a list built before kinds were tracked reports 0 (unknown), so a
 * caller can safely fall back to stat. */
int dir_list_kind(DirList* list, int index) {
    if (!list || !list->kinds || index < 0 || index >= list->count) return 0;
    return list->kinds[index];
}

/* Why this thread's last dir_list_raw returned NULL, as "<path>: <reason>"
 * ("No such file or directory", "Not a directory", "Permission denied",
 * "blocked by sandbox policy ..."). Borrowed from thread-local storage, valid
 * until this thread's next failed read or listing. */
const char* dir_list_error(const char* path) {
    if (s_read_fail_why == AETHER_FS_READ_FAIL_NONE)
        return "cannot list directory";
    if (s_read_fail_why == AETHER_FS_READ_FAIL_INVALID) return "cannot list directory: null path";
    return aether_fs_read_fail_message(path);
}

void dir_list_free(DirList* list) {
    if (!list) return;

    /* #462: free through the cap. Each entry name was minted by
     * fs_caps_strdup (strlen+1 bytes); the array is `capacity` slots. */
    for (int i = 0; i < list->count; i++) {
        char* e = list->entries[i];
        if (e) aether_caps_free(e, strlen(e) + 1);
    }
    if (list->entries)
        aether_caps_free(list->entries, (size_t)list->capacity * sizeof(char*));
    /* #966: the parallel kinds array is `capacity` ints. */
    if (list->kinds)
        aether_caps_free(list->kinds, (size_t)list->capacity * sizeof(int));
    aether_caps_free(list, sizeof(DirList));
}

// --- Glob: pattern matching for file discovery ---

#ifndef _WIN32
#include <glob.h>
#include <fnmatch.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

// Helper: add a path to a DirList
static void dirlist_add(DirList* list, const char* path) {
    /* A glob reports only paths the caller may read (#3743). fs_glob_raw
     * checks the directory it starts from, but a wildcard in a middle
     * component, "**", or a symlink under that directory can reach files
     * that check did not cover. */
    if (!aether_sandbox_check("fs_read", path)) return;
    /* #462: grow-by-one through the cap. capacity tracks the slot count
     * so dir_list_free releases the array with its exact size. */
    char** new_entries = (char**)aether_caps_realloc(
        list->entries, (size_t)list->capacity * sizeof(char*),
        (size_t)(list->count + 1) * sizeof(char*));
    if (!new_entries) return;
    list->entries = new_entries;
    list->capacity = list->count + 1;
    list->entries[list->count] = fs_caps_strdup(path);
    list->count++;
}

#ifdef _WIN32
// Simple glob-style pattern match for Windows (replaces fnmatch).
// Supports '*' (any sequence) and '?' (any single char).
// When the pattern does NOT start with '.', a leading dot in the name
// is not matched by '*' — mirroring FNM_PERIOD / POSIX semantics.
static int win_fnmatch(const char* pattern, const char* name) {
    const char* p = pattern;
    const char* n = name;
    const char* star_p = NULL;
    const char* star_n = NULL;

    // FNM_PERIOD semantics: if pattern doesn't start with '.',
    // a leading dot in name must not be matched by '*' or '?'.
    if (n[0] == '.' && p[0] != '.') return 0;

    while (*n) {
        if (*p == '*') {
            star_p = ++p;
            star_n = n;
            continue;
        }
        if (*p == '?' || *p == *n) {
            p++;
            n++;
            continue;
        }
        if (star_p) {
            p = star_p;
            n = ++star_n;
            continue;
        }
        return 0;
    }
    while (*p == '*') p++;
    return *p == '\0';
}

// Recursive walk for ** patterns (Windows). Each directory below the first
// is checked for reading before it is listed (the first was, by fs_glob_raw).
static void walk_recursive(const char* dir, const char* suffix_pattern, DirList* result,
                           int check) {
    if (check && !aether_sandbox_check("fs_read", dir)) return;
    WIN32_FIND_DATAA fd;
    int wide = 0;
    HANDLE h = fs_win_find_in(dir, &fd, &wide);   /* past MAX_PATH too, #3850 */
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        // Skip '.' and '..'
        if (fd.cFileName[0] == '.' &&
            (fd.cFileName[1] == '\0' ||
             (fd.cFileName[1] == '.' && fd.cFileName[2] == '\0'))) {
            continue;
        }

        char fullpath[4096];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", dir, fd.cFileName);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Skip dot-prefixed directories (.git, .aeb, .vscode, …)
            if (fd.cFileName[0] == '.') continue;
            walk_recursive(fullpath, suffix_pattern, result, 1);
        } else {
            if (win_fnmatch(suffix_pattern, fd.cFileName)) {
                dirlist_add(result, fullpath);
            }
        }
    } while (fs_win_find_next(h, &fd, wide));

    FindClose(h);
}

// walk_recursive inside an enforce block (#3751): `d` is `dir` opened
// through a verified handle, and each subdirectory is opened relative to
// it, a link (a junction) not entered, as the POSIX walk enters no symlink.
// FindFirstFileA by name listed whatever a junction swapped in after the
// check pointed at. `d` is closed here.
static void walk_recursive_verified(const char* dir, void* d, const char* suffix_pattern,
                                    DirList* result) {
    char name[MAX_PATH * 4];
    unsigned long attrs = 0;
    while (aether_sandbox_win_readdir(d, name, sizeof name, &attrs) > 0) {
        char fullpath[4096];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", dir, name);
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            // Skip dot-prefixed directories (.git, .aeb, .vscode, …)
            if (name[0] == '.') continue;
            // Entered only when it may be read (#3769), as walk_recursive.
            if (!aether_sandbox_check("fs_read", fullpath)) continue;
            void* sub = aether_sandbox_win_opendir_at(d, name);
            if (sub) walk_recursive_verified(fullpath, sub, suffix_pattern, result);
        } else if (win_fnmatch(suffix_pattern, name)) {
            dirlist_add(result, fullpath);
        }
    }
    aether_sandbox_win_closedir(d);
}
#else
// Recursive walk for ** patterns (POSIX).
// Skips '.' and '..', and skips dot-prefixed directories (e.g. .git, .aeb)
// from recursion — but matches dot-prefixed FILES against the suffix pattern.
// Without this, patterns like "**/.build.ae" or "**/.*.ae" would never find
// dot-prefixed config files.
static void walk_recursive(const char* dir, const char* suffix_pattern, DirList* result,
                           int check) {
    // Each directory below the first is checked for reading before it is
    // listed (the first was, by fs_glob_raw).
    if (check && !aether_sandbox_check("fs_read", dir)) return;
    /* Inside an enforce block each directory is opened as checked, its path
     * walked with no link followed, so a symlink swapped in at any level is
     * refused there instead of listed (#3751). */
    DIR* d = aether_sandbox_levels_here() > 0 ? (DIR*)aether_sandbox_opendir(dir) : opendir(dir);
    if (!d) return;

    struct dirent* entry;
    while ((entry = readdir(d)) != NULL) {
        // Always skip '.' and '..'
        if (entry->d_name[0] == '.' &&
            (entry->d_name[1] == '\0' ||
             (entry->d_name[1] == '.' && entry->d_name[2] == '\0'))) {
            continue;
        }

        char fullpath[4096];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", dir, entry->d_name);

        struct stat st;
        if (stat(fullpath, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            // Skip dot-prefixed directories (.git, .aeb, .vscode, …) from
            // recursion. Most build/config systems keep these as opaque
            // metadata, and the existing aeb scan excluded them too.
            if (entry->d_name[0] == '.') continue;
            walk_recursive(fullpath, suffix_pattern, result, 1);
        } else {
            // Match suffix pattern against the file name. Use FNM_PERIOD
            // to require explicit leading-dot matching for dot-prefixed
            // files — that matches POSIX shell-glob expectations and
            // means a pattern like ".*.ae" picks up ".build.ae" while
            // "*.ae" still doesn't.
            if (fnmatch(suffix_pattern, entry->d_name, FNM_PERIOD) == 0) {
                dirlist_add(result, fullpath);
            }
        }
    }
    closedir(d);
}

/* A glob inside an enforce block (#3751), POSIX: what glob(3) with no flags
 * answers, but every directory it reads opened as checked (its path walked
 * with no link followed), so a symlink swapped in after the check is
 * refused rather than listed. One component of the pattern at a time: a
 * literal one is joined on, a wildcard one matched (fnmatch, FNM_PERIOD:
 * a leading dot only by a pattern that names it) against the directory's
 * entries. Sorted, as glob(3) sorts. */
typedef struct { char** v; size_t n, cap; } GlobAcc;   /* #462: cap-accounted */

static void glob_acc_add(GlobAcc* a, const char* p, size_t len, int slash) {
    if (a->n == a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 16;
        char** nv = (char**)aether_caps_realloc(a->v, a->cap * sizeof(char*), nc * sizeof(char*));
        if (!nv) return;
        a->v = nv;
        a->cap = nc;
    }
    char* s = (char*)aether_caps_malloc(len + (slash ? 2 : 1));
    if (!s) return;
    memcpy(s, p, len);
    if (slash) s[len++] = '/';
    s[len] = '\0';
    a->v[a->n++] = s;
}

static int glob_meta(const char* s) {
    for (; *s; s++) {
        if (*s == '*' || *s == '?' || *s == '[') return 1;
        if (*s == '\\' && s[1]) s++;
    }
    return 0;
}

static int glob_is_dir_checked(const char* path) {
    AetherSandboxStat st;
    return aether_sandbox_stat(path, 0, &st) == 0 && st.kind == AETHER_SANDBOX_KIND_DIR;
}

/* `base` is the directory reached so far ("" for the current one, "/" for
 * the root), `rest` the pattern still to match. */
static void glob_checked_rec(const char* base, const char* rest, GlobAcc* acc) {
    while (*rest == '/') rest++;
    if (!*rest) return;
    const char* end = strchr(rest, '/');
    size_t clen = end ? (size_t)(end - rest) : strlen(rest);
    if (clen > 255) return;
    char comp[256];
    memcpy(comp, rest, clen);
    comp[clen] = '\0';
    const char* tail = NULL;
    if (end) {
        tail = end;
        while (*tail == '/') tail++;
    }
    size_t blen = strlen(base);
    char path[4096];
    if (!glob_meta(comp)) {
        /* A literal component, with its escapes taken off as glob(3) does. */
        char lit[256];
        size_t k = 0;
        for (size_t i = 0; i < clen; i++) {
            if (comp[i] == '\\' && i + 1 < clen) i++;
            lit[k++] = comp[i];
        }
        lit[k] = '\0';
        int n = blen == 0 ? snprintf(path, sizeof path, "%s", lit)
              : base[blen - 1] == '/' ? snprintf(path, sizeof path, "%s%s", base, lit)
              : snprintf(path, sizeof path, "%s/%s", base, lit);
        if (n < 0 || (size_t)n >= sizeof path) return;
        if (!tail) {
            AetherSandboxStat st;
            if (aether_sandbox_stat(path, 1, &st) == 0) glob_acc_add(acc, path, (size_t)n, 0);
        } else if (!*tail) {
            if (glob_is_dir_checked(path)) glob_acc_add(acc, path, (size_t)n, 1);
        } else {
            glob_checked_rec(path, tail, acc);
        }
        return;
    }
    DIR* d = (DIR*)aether_sandbox_opendir(blen ? base : ".");
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        const char* name = e->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        if (fnmatch(comp, name, FNM_PERIOD) != 0) continue;
        int n = blen == 0 ? snprintf(path, sizeof path, "%s", name)
              : base[blen - 1] == '/' ? snprintf(path, sizeof path, "%s%s", base, name)
              : snprintf(path, sizeof path, "%s/%s", base, name);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        if (!tail) {
            glob_acc_add(acc, path, (size_t)n, 0);
        } else if (!*tail) {
            if (glob_is_dir_checked(path)) glob_acc_add(acc, path, (size_t)n, 1);
        } else {
            glob_checked_rec(path, tail, acc);
        }
    }
    closedir(d);
}

static int glob_cmp(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

static void glob_checked_posix(const char* pattern, DirList* result) {
    GlobAcc acc = { NULL, 0, 0 };
    glob_checked_rec(pattern[0] == '/' ? "/" : "", pattern, &acc);
    if (acc.n > 1) qsort(acc.v, acc.n, sizeof(char*), glob_cmp);
    for (size_t i = 0; i < acc.n; i++) {
        dirlist_add(result, acc.v[i]);
        aether_caps_free(acc.v[i], strlen(acc.v[i]) + 1);
    }
    if (acc.v) aether_caps_free(acc.v, acc.cap * sizeof(char*));
}
#endif

// The fs_read check for a glob (#3743): on the directory the glob starts
// reading, which is the pattern up to the separator before its first
// wildcard. "src/**/*.c" and "src/*.c" read "src", "/x*" reads "/", "*.c"
// reads ".". A pattern with no wildcard is only looked up, so it is
// checked itself, as file_exists checks a path. Windows has no '[' class,
// so there '[' is an ordinary character.
static int fs_glob_allowed(const char* pattern) {
#ifdef _WIN32
    const char* wild = "*?";
#else
    const char* wild = "*?[";
#endif
    size_t first = strcspn(pattern, wild);
    if (pattern[first] == '\0') return aether_sandbox_check("fs_read", pattern);
    size_t cut = first;
    while (cut > 0 && pattern[cut - 1] != '/' && pattern[cut - 1] != '\\') cut--;
    if (cut == 0) return aether_sandbox_check("fs_read", ".");
    size_t n = cut - 1;   /* without the separator */
    if (n == 0) n = 1;    /* a pattern in the root starts at the root */
#ifdef _WIN32
    if (n == 2 && pattern[1] == ':') n = 3;   /* the drive's root, not its current directory */
#endif
    char dir[4096];
    if (n >= sizeof(dir)) return 0;
    memcpy(dir, pattern, n);
    dir[n] = '\0';
    return aether_sandbox_check("fs_read", dir);
}

DirList* fs_glob_raw(const char* pattern) {
    if (!pattern) return NULL;
    if (!fs_glob_allowed(pattern)) return NULL;   /* #3743 */

    DirList* result = (DirList*)aether_caps_malloc(sizeof(DirList)); /* #462 */
    if (!result) return NULL;
    result->entries = NULL;
    result->count = 0;
    result->capacity = 0;
    result->kinds = NULL;   /* #966: globs carry no d_type; kind stays unknown */

#ifdef _WIN32
    // Check for ** (recursive glob)
    const char* dstar = strstr(pattern, "/**/");
    if (dstar) {
        char dir[4096];
        int dirlen = (int)(dstar - pattern);
        if (dirlen == 0) {
            memcpy(dir, ".", 2);
        } else {
            strncpy(dir, pattern, dirlen);
            dir[dirlen] = '\0';
        }
        const char* suffix = dstar + 4;  // skip "/**/"

        // `**` matches zero-or-more directories, so files directly in the
        // base dir must match too. walk_recursive already matches files at
        // every level it visits — including the top-level `dir` — so a
        // separate base-dir scan here would re-emit every root-level match
        // (issue #1279). Rely solely on the walk.
        if (aether_sandbox_levels_here() > 0) {
            void* d = aether_sandbox_win_opendir(dir, NULL);
            if (d) walk_recursive_verified(dir, d, suffix, result);
        } else {
            walk_recursive(dir, suffix, result, 0);   /* dir: fs_glob_allowed, above */
        }
    } else if (aether_sandbox_levels_here() > 0) {
        // Simple glob inside an enforce block (#3751): the pattern's
        // directory opened through a verified handle, its last part matched
        // by the file system as FindFirstFileA matches it, the results
        // named as below.
        const char* last_slash = strrchr(pattern, '/');
        const char* last_bslash = strrchr(pattern, '\\');
        const char* sep = (last_bslash > last_slash) ? last_bslash : last_slash;
        size_t dir_prefix_len = sep ? (size_t)(sep - pattern) + 1 : 0;
        char dir[4096];
        if (dir_prefix_len == 0) {
            memcpy(dir, ".", 2);
        } else if (dir_prefix_len < sizeof(dir)) {
            size_t dl = dir_prefix_len - 1;
            if (dl == 0) dl = 1;                          /* "\x*": the root */
            if (dl == 2 && pattern[1] == ':') dl = 3;     /* "C:\x*": the drive's root */
            memcpy(dir, pattern, dl);
            dir[dl] = '\0';
        } else {
            return result;
        }
        void* d = aether_sandbox_win_opendir(dir, pattern + dir_prefix_len);
        if (d) {
            char name[MAX_PATH * 4];
            unsigned long attrs = 0;
            while (aether_sandbox_win_readdir(d, name, sizeof name, &attrs) > 0) {
                if (attrs & FILE_ATTRIBUTE_DIRECTORY) continue;
                char full[4096];
                if (dir_prefix_len + strlen(name) >= sizeof(full)) continue;
                memcpy(full, pattern, dir_prefix_len);
                snprintf(full + dir_prefix_len, sizeof(full) - dir_prefix_len, "%s", name);
                dirlist_add(result, full);
            }
            aether_sandbox_win_closedir(d);
        }
    } else {
        // Simple glob (no **). FindFirstFileA matches against the full
        // `pattern` but its WIN32_FIND_DATA::cFileName is the BARE file name,
        // with no directory component. POSIX glob(3) returns full paths
        // (`subdir/foo.c`), so to keep parity we must reattach the pattern's
        // directory prefix — otherwise a Windows caller globbing `dir/*.c`
        // gets back `foo.c` it can't open relative to CWD (issue #1367).
        // Split the leading directory off `pattern` at the last separator
        // (Windows accepts both '/' and '\\').
        const char* last_slash = strrchr(pattern, '/');
        const char* last_bslash = strrchr(pattern, '\\');
        const char* sep = (last_bslash > last_slash) ? last_bslash : last_slash;
        size_t dir_prefix_len = sep ? (size_t)(sep - pattern) + 1 : 0; // includes the separator

        WIN32_FIND_DATAA fd;
        int wide = 0;
        HANDLE h = fs_win_find_first(pattern, &fd, &wide);   /* #3850 */
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    if (dir_prefix_len > 0) {
                        char full[4096];
                        // Copy the pattern's dir prefix verbatim (preserving the
                        // caller's separator), then the bare match name.
                        if (dir_prefix_len < sizeof(full)) {
                            memcpy(full, pattern, dir_prefix_len);
                            snprintf(full + dir_prefix_len,
                                     sizeof(full) - dir_prefix_len,
                                     "%s", fd.cFileName);
                            dirlist_add(result, full);
                        }
                    } else {
                        dirlist_add(result, fd.cFileName);
                    }
                }
            } while (fs_win_find_next(h, &fd, wide));
            FindClose(h);
        }
    }
#else
    // Check for ** (recursive glob)
    const char* dstar = strstr(pattern, "/**/");
    if (dstar) {
        // Split: prefix is the directory, suffix is the file pattern
        // e.g., "src/**/*.c" → dir="src", suffix="*.c"
        char dir[4096];
        int dirlen = (int)(dstar - pattern);
        if (dirlen == 0) {
            memcpy(dir, ".", 2);
        } else {
            strncpy(dir, pattern, dirlen);
            dir[dirlen] = '\0';
        }
        const char* suffix = dstar + 4;  // skip "/**/"

        // `**` matches zero-or-more directories, so files directly in the
        // base dir must match too. walk_recursive already matches files at
        // every level it visits — including the top-level `dir` — so it
        // covers the zero-depth case on its own. A separate base-dir glob
        // here would re-emit every root-level match (issue #1279), so we
        // rely solely on the walk.
        walk_recursive(dir, suffix, result, 0);   /* dir: fs_glob_allowed, above */
    } else if (aether_sandbox_levels_here() > 0) {
        /* glob(3) reads each directory by name, so inside an enforce block
         * it is expanded here a component at a time, each directory opened
         * as checked (#3751); what glob(3) returns, in its order. */
        glob_checked_posix(pattern, result);
    } else {
        // Simple glob (no **)
        glob_t g;
        if (glob(pattern, 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; i++) {
                dirlist_add(result, g.gl_pathv[i]);
            }
            globfree(&g);
        }
    }
#endif

    return result;
}

// Multi-pattern glob: takes a list of patterns, returns merged DirList.
// The list is an ArrayList (from std.list) containing string pointers.
extern int list_size(void*);
extern void* list_get_raw(void*, int);
// String-ABI accessor: list_get_raw may return a magic AetherString*
// (heap-built) or a raw const char* (literal/args_get). Unwrap so we
// hand fs_glob_raw the payload pointer, not the struct header (#688).
extern const char* aether_string_data(const void*);

DirList* fs_glob_multi_raw(void* pattern_list) {
    if (!pattern_list) return NULL;

    DirList* result = (DirList*)aether_caps_malloc(sizeof(DirList)); /* #462 */
    if (!result) return NULL;
    result->entries = NULL;
    result->count = 0;
    result->capacity = 0;
    result->kinds = NULL;   /* #966: globs carry no d_type; kind stays unknown */

    int n = list_size(pattern_list);
    for (int i = 0; i < n; i++) {
        const char* pattern = aether_string_data(list_get_raw(pattern_list, i));
        if (!pattern) continue;
        /* One refused pattern refuses the call, as fs_glob_raw refuses it,
         * rather than reading as a pattern that matched nothing (#3743). */
        if (!fs_glob_allowed(pattern)) {
            dir_list_free(result);
            return NULL;
        }

        DirList* partial = fs_glob_raw(pattern);
        if (!partial) continue;

        for (int j = 0; j < partial->count; j++) {
            dirlist_add(result, partial->entries[j]);
        }
        dir_list_free(partial);
    }

    return result;
}

/* ===================================================================
 * #632 — Lexical path ops: path_clean, path_rel, path_is_within_base.
 *
 * Pure string operations (no filesystem access). Match Go's
 * filepath.Clean / Rel semantics — that's the reference every
 * porter checks against, and a one-byte deviation in `..` resolution
 * is a directory-traversal CVE.
 *
 * POSIX semantics:
 *   - collapse `//`, `./`
 *   - resolve `..` against a segment stack (drop the parent)
 *   - preserve a leading `/`
 *   - preserve UNRESOLVED leading `..` on a relative path
 *     (`../../x` cleans to `../../x`, NOT `x`)
 *   - empty input → "."
 *   - trailing `/` is dropped except for the root `/` itself
 * =================================================================== */

/* Walks `path` segment-by-segment using a stack of (start, len) pairs
 * into `path`. Tracks how many leading `..` we couldn't resolve
 * (relative paths only). Reconstructs into a fresh counted string the
 * caller owns. */
static AetherString* path_clean_str(const char* path) {
    if (!path) return string_new_with_length(".", 1);

    size_t in_len = strlen(path);
    if (in_len == 0) return string_new_with_length(".", 1);

    /* #1369: a Windows volume prefix ("C:", "\\server\share") is not a
     * segment and must be copied through untouched; rootedness is then the
     * separator that follows it, so "C:\a" is absolute while "C:a" is
     * drive-relative. On POSIX vol is always 0 and this reduces to the
     * original leading-'/' test. */
    size_t vol = path_volume_len(path, in_len);
    int rooted = (vol < in_len && path_is_sep(path[vol]));

    /* Segment stack — at most one entry per byte of input. */
    struct seg { size_t start; size_t len; };
    /* #462: proportional to the (plugin-supplied) path length — gate it;
     * internal/transient, freed through the cap with this same size on
     * every exit. */
    size_t stk_bytes = sizeof(struct seg) * (in_len + 1);
    struct seg* stk = (struct seg*)aether_caps_malloc(stk_bytes);
    if (!stk) return NULL;
    size_t sp = 0;
    /* Count of leading `..` we couldn't resolve (relative paths only). */
    size_t leading_dotdot = 0;

    size_t i = rooted ? vol + 1 : vol;
    while (i < in_len) {
        /* Skip consecutive separators. */
        while (i < in_len && path_is_sep(path[i])) i++;
        if (i >= in_len) break;
        size_t start = i;
        while (i < in_len && !path_is_sep(path[i])) i++;
        size_t len = i - start;
        /* "." — skip. */
        if (len == 1 && path[start] == '.') continue;
        /* ".." — pop or push. */
        if (len == 2 && path[start] == '.' && path[start + 1] == '.') {
            if (sp > leading_dotdot) {
                /* Can pop a real segment. */
                sp--;
            } else if (!rooted) {
                /* Relative path with no resolvable parent: preserve. */
                stk[sp].start = start;
                stk[sp].len = 2;
                sp++;
                leading_dotdot++;
            }
            /* Rooted: ".." at the root is dropped (POSIX). */
            continue;
        }
        /* Regular segment. */
        stk[sp].start = start;
        stk[sp].len = len;
        sp++;
    }

    /* Total output length: volume + leading separator + segments joined. */
    size_t total = vol + (rooted ? 1 : 0);
    for (size_t k = 0; k < sp; k++) {
        if (k > 0) total += 1;  /* separator */
        total += stk[k].len;
    }
    /* Nothing left: the volume root if rooted, else "." (kept after a volume,
     * so "C:" cleans to "C:.", a drive-relative current directory). */
    if (sp == 0) {
        AetherString* empty = string_alloc_inline(vol + 1);
        if (!empty) { aether_caps_free(stk, stk_bytes); return NULL; }
        memcpy(empty->data, path, vol);
        empty->data[vol] = rooted ? PATH_SEP_CHAR : '.';
        aether_caps_free(stk, stk_bytes);
        return empty;
    }

    AetherString* res = string_alloc_inline(total);
    if (!res) { aether_caps_free(stk, stk_bytes); return NULL; }
    char* out = res->data;
    size_t o = 0;
    memcpy(out, path, vol);
    o += vol;
    if (rooted) out[o++] = PATH_SEP_CHAR;
    for (size_t k = 0; k < sp; k++) {
        if (k > 0) out[o++] = PATH_SEP_CHAR;
        memcpy(out + o, path + stk[k].start, stk[k].len);
        o += stk[k].len;
    }
    aether_caps_free(stk, stk_bytes);
    return res;
}

char* path_clean(const char* path) {
    return (char*)path_clean_str(path);
}

/* Lexical containment: does the cleaned `target` lie within cleaned
 * `base`? Returns 1 yes, 0 no. Pure-string — never touches the
 * filesystem (no realpath, no stat). The right primitive for
 * pre-validation in a blob store / static-file server / archive
 * extractor: reject the request BEFORE you open(2) the path.
 *
 * Both paths are cleaned via path_clean first. After that:
 *   - identical → within
 *   - `target` starts with `base + "/"` → within
 *   - anything else → not within
 *
 * Treats `base == "/"` specially (any absolute target is within).
 * Symlinks are NOT followed — this is the lexical check. If a
 * symlink under `base` points outside, that's an open-time concern
 * separate from this function.
 */
int path_is_within_base(const char* base, const char* target) {
    if (!base || !target) return 0;
    AetherString* cbs = path_clean_str(base);
    AetherString* cts = path_clean_str(target);
    if (!cbs || !cts) { string_release(cbs); string_release(cts); return 0; }
    const char* cb = cbs->data;
    const char* ct = cts->data;
    size_t bl = cbs->length;
    size_t tl = cts->length;

    /* #1369: compare with the platform's separator and case rules. Byte
     * comparison against a hardcoded '/' let a backslash path slip past the
     * boundary test on Windows, and path_clean not collapsing `..` there meant
     * an escaping target could be reported as contained. */
    int within = 0;
    size_t bvol = path_volume_len(cb, bl);
    if (bl == bvol + 1 && path_is_sep(cb[bvol]) &&
        path_span_equal(cb, ct, bvol)) {
        /* base is the volume root: any target on that volume is within. */
        within = (tl > bvol && path_is_sep(ct[bvol])) ? 1 : 0;
    } else if (tl == bl && path_span_equal(cb, ct, bl)) {
        within = 1;
    } else if (tl > bl && path_span_equal(cb, ct, bl) && path_is_sep(ct[bl])) {
        within = 1;
    }
    string_release(cbs);
    string_release(cts);
    return within;
}

/* path_rel(base, target) — "what's the relative path from base to
 * target?" Matches Go filepath.Rel: returns a path that, joined onto
 * base and cleaned, equals target.
 *
 * Returns a counted string the caller owns on success, NULL when there's no
 * relative path (one is absolute and the other isn't, or target is
 * outside base on Windows-style drive boundaries — not a concern on
 * POSIX). For POSIX:
 *   - both must be absolute, or both relative
 *   - if base==target → "."
 *   - shared prefix gets dropped; remaining base segments → "..",
 *     remaining target segments stay
 *
 * Used by porters who want to show a path RELATIVE to a project
 * root in logs / errors / UI. Less security-critical than
 * is_within_base; the lexical computation is the same shape.
 */
char* path_rel(const char* base, const char* target) {
    if (!base || !target) return NULL;
    AetherString* cbs = path_clean_str(base);
    AetherString* cts = path_clean_str(target);
    if (!cbs || !cts) { string_release(cbs); string_release(cts); return NULL; }
    const char* cb = cbs->data;
    const char* ct = cts->data;
    size_t bl = cbs->length;
    size_t tl = cts->length;
    /* #1369: a relative path between different volumes does not exist, and
     * mixing absolute with relative has no answer either. */
    size_t bvol = path_volume_len(cb, bl);
    size_t tvol = path_volume_len(ct, tl);
    if (bvol != tvol || !path_span_equal(cb, ct, bvol)) {
        string_release(cbs); string_release(cts); return NULL;
    }
    int b_root = (bvol < bl && path_is_sep(cb[bvol]));
    int t_root = (tvol < tl && path_is_sep(ct[tvol]));
    if (b_root != t_root) {
        string_release(cbs); string_release(cts); return NULL;
    }
    /* Find shared-prefix segments. */
    size_t bi = b_root ? bvol + 1 : bvol;
    size_t ti = t_root ? tvol + 1 : tvol;
    while (bi < bl && ti < tl) {
        /* Compare next segment in cb vs ct. */
        size_t bsa = bi, tsa = ti;
        while (bi < bl && !path_is_sep(cb[bi])) bi++;
        while (ti < tl && !path_is_sep(ct[ti])) ti++;
        if ((bi - bsa) != (ti - tsa) ||
            !path_span_equal(cb + bsa, ct + tsa, bi - bsa)) {
            /* Diverged — rewind to start of this segment. */
            bi = bsa;
            ti = tsa;
            break;
        }
        if (bi < bl && path_is_sep(cb[bi])) bi++;
        if (ti < tl && path_is_sep(ct[ti])) ti++;
    }
    /* `bi` is at the first byte of the unmatched base remainder,
     * `ti` at the first byte of the unmatched target remainder. */
    /* Count remaining base segments → that many "..". A remaining base
     * segment that is itself ".." (only possible as a leading segment of a
     * relative path, once cleaned) names a directory above the shared root
     * whose name is unknown, so no relative path reaches target from there:
     * no answer, as Go's filepath.Rel. Climbing it with another ".." gave
     * rel("../a", "b") = "../../b", which joined onto base is "../../b",
     * not "b". */
    size_t up = 0;
    {
        size_t p = bi;
        while (p < bl) {
            size_t seg = p;
            up++;
            while (p < bl && !path_is_sep(cb[p])) p++;
            if (p - seg == 2 && cb[seg] == '.' && cb[seg + 1] == '.') {
                string_release(cbs); string_release(cts); return NULL;
            }
            if (p < bl) p++;
        }
    }
    /* Build output: up * "../" + (target remainder). */
    size_t out_cap = up * 3 + (tl - ti) + 2;
    char* out = (char*)aether_caps_malloc(out_cap);
    if (!out) { string_release(cbs); string_release(cts); return NULL; }
    size_t o = 0;
    for (size_t u = 0; u < up; u++) {
        out[o++] = '.';
        out[o++] = '.';
        if (u + 1 < up || ti < tl) out[o++] = PATH_SEP_CHAR;
    }
    if (ti < tl) {
        memcpy(out + o, ct + ti, tl - ti);
        o += tl - ti;
    }
    if (o == 0) {
        out[o++] = '.';
    }
    out[o] = '\0';
    string_release(cbs);
    string_release(cts);
    return (char*)string_adopt_caps_buffer(out, o, out_cap);
}

// ============================================================
// #977: recursive directory walk + filesystem change notification
// ============================================================

/* A closure box, as generated code lays it out (runtime/aether_closure_abi.h,
 * #3622). `env` is the implicit first argument to `fn`. The box (and its
 * env) is malloc'd by _aether_box_closure and OWNED by the callee. */
typedef _AeClosureBox AeFsClosure;

/* The callback is read only during the walk: `fs_walk_raw`'s `cb` is
 * declared `@noescape` (#2523), so the box is the caller's stack and the
 * env the caller's to release once the walk returns. Nothing here frees
 * either. */

/* Walk paths are built into one shared heap buffer (append the entry name,
 * recurse, truncate back) so recursion costs no per-level path storage. */
#define FS_WALK_PATH_CAP 4096

/* Resolve an entry kind when the readdir sweep couldn't (DT_UNKNOWN — some
 * filesystems don't fill d_type). lstat so a symlink reports as symlink. */
static int fs_walk_stat_kind(const char* path) {
#ifdef _WIN32
    DWORD attr = fs_win_attrs(path);   /* past MAX_PATH too, #3850 */
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    return fs_winattr_to_kind(attr);
#else
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (S_ISLNK(st.st_mode))  return FS_STAT_KIND_SYMLINK;
    if (S_ISREG(st.st_mode))  return FS_STAT_KIND_FILE;
    if (S_ISDIR(st.st_mode))  return FS_STAT_KIND_DIR;
    return FS_STAT_KIND_OTHER;
#endif
}

/* Recursive worker. `buf` holds the current directory path (`len` bytes,
 * NUL-terminated); entries are appended as "/name" for the callback and the
 * buffer is truncated back after each. Returns 2 as soon as the callback
 * asks to stop (propagates all the way out), 0 otherwise. */
/* `parent_fd` (POSIX): the directory `buf`'s last name is opened from,
 * not followed, so a subdirectory swapped for a symlink during the walk is
 * not entered (#3751); -1 for the root, opened as the sandbox checked it. */
static int fs_walk_recurse(char* buf, size_t len, int depth,
                           int (*cb)(void*, const char*, int, int), void* env,
                           int* count, int parent_fd) {
    /* Each directory is a listing, checked for reading before it is read:
     * the root's check in fs_walk_raw covers depth 1, and a directory below
     * it that is refused is reported (its parent's listing named it) but
     * not entered. */
    if (depth > 1 && !aether_sandbox_check("fs_read", buf)) return 0;
#ifdef _WIN32
    (void)parent_fd;
    /* Build the search pattern in the shared path buffer (append the
     * slash-wildcard suffix, FindFirstFile copies it, restore) — no
     * per-recursion-level stack array, so deep trees cost no stack. */
    if (len + 2 >= FS_WALK_PATH_CAP) return 0;  /* path too deep — prune */
    buf[len] = '/';
    buf[len + 1] = '*';
    buf[len + 2] = '\0';
    WIN32_FIND_DATAA fd;
    int wide = 0;
    HANDLE h = fs_win_find_first(buf, &fd, &wide);   /* past MAX_PATH too, #3850 */
    buf[len] = '\0';
    if (h == INVALID_HANDLE_VALUE) return 0;    /* unreadable dir — skip */
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        size_t nlen = strlen(fd.cFileName);
        if (len + 1 + nlen >= FS_WALK_PATH_CAP) continue;  /* too long: prune */
        buf[len] = '/';
        memcpy(buf + len + 1, fd.cFileName, nlen + 1);
        int kind = fs_winattr_to_kind(fd.dwFileAttributes);
        (*count)++;
        int rc = cb(env, buf, kind, depth);
        if (rc == 2) { buf[len] = '\0'; FindClose(h); return 2; }
        if (rc != 1 && kind == FS_STAT_KIND_DIR) {
            if (fs_walk_recurse(buf, len + 1 + nlen, depth + 1,
                                cb, env, count, -1) == 2) {
                buf[len] = '\0';
                FindClose(h);
                return 2;
            }
        }
        buf[len] = '\0';
    } while (fs_win_find_next(h, &fd, wide));
    FindClose(h);
#else
    DIR* dir;
    if (parent_fd < 0) {
        dir = (DIR*)aether_sandbox_opendir(buf);
    } else {
        const char* name = buf + len;
        while (name > buf && name[-1] != '/') name--;
        int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        dir = fd < 0 ? NULL : fdopendir(fd);
        if (!dir && fd >= 0) close(fd);
    }
    if (!dir) return 0;                         /* unreadable dir — skip */
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        size_t nlen = strlen(entry->d_name);
        if (len + 1 + nlen >= FS_WALK_PATH_CAP) continue;  /* too long: prune */
        buf[len] = '/';
        memcpy(buf + len + 1, entry->d_name, nlen + 1);
        int kind = fs_dtype_to_kind(entry->d_type);
        if (kind == 0) kind = fs_walk_stat_kind(buf);   /* DT_UNKNOWN fallback */
        (*count)++;
        int rc = cb(env, buf, kind, depth);
        if (rc == 2) { buf[len] = '\0'; closedir(dir); return 2; }
        if (rc != 1 && kind == FS_STAT_KIND_DIR) {
            /* Only genuine directories are entered — a symlink to a
             * directory reports kind 3 and is never followed (no cycles). */
            if (fs_walk_recurse(buf, len + 1 + nlen, depth + 1,
                                cb, env, count, dirfd(dir)) == 2) {
                buf[len] = '\0';
                closedir(dir);
                return 2;
            }
        }
        buf[len] = '\0';
    }
    closedir(dir);
#endif
    return 0;
}

#ifdef _WIN32
/* fs_walk_recurse inside an enforce block (#3751): `dir` is the directory
 * `buf` names, opened through a verified handle, and each subdirectory is
 * opened relative to it, a link there refused (a junction swapped in for a
 * directory during the walk is not entered), as the POSIX walk opens one
 * with O_NOFOLLOW from its parent. `dir` is closed here. */
static int fs_walk_recurse_verified(char* buf, size_t len, int depth,
                                    int (*cb)(void*, const char*, int, int), void* env,
                                    int* count, void* dir) {
    char name[MAX_PATH * 4];
    unsigned long attrs = 0;
    int r;
    while ((r = aether_sandbox_win_readdir(dir, name, sizeof name, &attrs)) > 0) {
        size_t nlen = strlen(name);
        if (len + 1 + nlen >= FS_WALK_PATH_CAP) continue;  /* too long: prune */
        buf[len] = '/';
        memcpy(buf + len + 1, name, nlen + 1);
        int kind = fs_winattr_to_kind((DWORD)attrs);
        (*count)++;
        int rc = cb(env, buf, kind, depth);
        if (rc == 2) { buf[len] = '\0'; aether_sandbox_win_closedir(dir); return 2; }
        /* A directory below the root is entered only when it may be read
         * (#3769), the check audited as fs_walk_recurse's is. */
        if (rc != 1 && kind == FS_STAT_KIND_DIR && aether_sandbox_check("fs_read", buf)) {
            void* sub = aether_sandbox_win_opendir_at(dir, name);
            if (sub && fs_walk_recurse_verified(buf, len + 1 + nlen, depth + 1,
                                                cb, env, count, sub) == 2) {
                buf[len] = '\0';
                aether_sandbox_win_closedir(dir);
                return 2;
            }
        }
        buf[len] = '\0';
    }
    aether_sandbox_win_closedir(dir);
    return 0;
}
#endif

int fs_walk_raw(const char* root, void* cb_box) {
    if (!root || !cb_box) return -1;
    if (!aether_sandbox_check("fs_read", root)) return -1;
    size_t rlen = strlen(root);
    if (rlen == 0 || rlen >= FS_WALK_PATH_CAP) return -1;
    int root_kind = fs_walk_stat_kind(root);
    if (root_kind == 0) return -1;

    AeFsClosure clo = *(AeFsClosure*)cb_box;
    int (*cb)(void*, const char*, int, int) =
        (int (*)(void*, const char*, int, int))clo.fn;

    /* #462: the path buffer goes through the capability allocator like the
     * rest of the module's traversal storage. */
    char* buf = (char*)aether_caps_malloc(FS_WALK_PATH_CAP);
    if (!buf) return -1;
    memcpy(buf, root, rlen + 1);
    /* Trim trailing separators so joined paths don't double the slash. */
    while (rlen > 1 && buf[rlen - 1] == '/') buf[--rlen] = '\0';

    int count = 1;
    int rc = cb(clo.env, buf, root_kind, 0);    /* the root is visited too */
    if (rc != 1 && rc != 2 && root_kind == FS_STAT_KIND_DIR) {
#ifdef _WIN32
        if (aether_sandbox_levels_here() > 0) {
            void* dir = aether_sandbox_win_opendir(buf, NULL);
            if (dir) fs_walk_recurse_verified(buf, rlen, 1, cb, clo.env, &count, dir);
        } else
#endif
        fs_walk_recurse(buf, rlen, 1, cb, clo.env, &count, -1);
    }

    aether_caps_free(buf, FS_WALK_PATH_CAP);
    return count;
}

// ---- watch: coarse change notification on one directory (or file) ----

#if defined(__linux__)
#include <sys/inotify.h>
#include <poll.h>
typedef struct { int ifd; int wd; } AeFsWatch;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__) || defined(__DragonFly__)
#include <sys/event.h>
#include <sys/time.h>
typedef struct { int kq; int dirfd; } AeFsWatch;
#elif defined(_WIN32)
/* `h` a change notification by name; or, inside an enforce block (#3751),
 * `dir` the directory opened and verified, read with ReadDirectoryChangesW
 * into `buf`, `ev` signalled when a read completes. */
typedef struct {
    HANDLE h;
    HANDLE dir;
    HANDLE ev;
    OVERLAPPED ov;
    DWORD buf[1024];
} AeFsWatch;
#define AE_FS_WATCH_FILTER (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | \
                            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |    \
                            FILE_NOTIFY_CHANGE_ATTRIBUTES)
static int ae_fs_watch_arm(AeFsWatch* w) {
    ResetEvent(w->ev);
    memset(&w->ov, 0, sizeof w->ov);
    w->ov.hEvent = w->ev;
    return ReadDirectoryChangesW(w->dir, w->buf, sizeof w->buf, FALSE, AE_FS_WATCH_FILTER, NULL,
                                 &w->ov, NULL) ? 0 : -1;
}
#else
typedef struct { int unused; } AeFsWatch;
#endif

void* fs_watch_open_raw(const char* path) {
    if (!path) return NULL;
    if (!aether_sandbox_check("fs_read", path)) return NULL;

#if defined(__linux__)
    const uint32_t mask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO |
                          IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return NULL;
    int wd;
    if (aether_sandbox_levels_here() > 0) {
        /* Inside an enforce block (#3751) what is watched is what the check
         * saw: opened by the walk, and watched through /proc/self/fd/N,
         * which names that file and nothing a swap can change. Where /proc
         * is not mounted, by name, and the name's file compared with the
         * one opened right after (a swap in between is refused). */
        int lfd = aether_sandbox_open_lookup(path);
        if (lfd < 0) { close(ifd); return NULL; }
        char self[64];
        snprintf(self, sizeof self, "/proc/self/fd/%d", lfd);
        wd = inotify_add_watch(ifd, self, mask);
        if (wd < 0 && errno == ENOENT) {
            struct stat held, named;
            wd = inotify_add_watch(ifd, path, mask);
            if (wd >= 0 && (fstat(lfd, &held) != 0 || stat(path, &named) != 0 ||
                            held.st_dev != named.st_dev || held.st_ino != named.st_ino)) {
                inotify_rm_watch(ifd, wd);
                wd = -1;
            }
        }
        close(lfd);
    } else {
        wd = inotify_add_watch(ifd, path, mask);
    }
    if (wd < 0) { close(ifd); return NULL; }
    AeFsWatch* w = (AeFsWatch*)aether_caps_malloc(sizeof(AeFsWatch));
    if (!w) { inotify_rm_watch(ifd, wd); close(ifd); return NULL; }
    w->ifd = ifd;
    w->wd = wd;
    return w;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__) || defined(__DragonFly__)
    /* O_EVTONLY (macOS) opens for event monitoring without blocking
     * unmount; elsewhere a plain read-only descriptor serves. */
    /* Opened where the check saw it, inside an enforce block (#3751). */
#ifdef O_EVTONLY
    int dirfd = aether_sandbox_open(path, O_EVTONLY | O_CLOEXEC, 0);
#else
    int dirfd = aether_sandbox_open(path, O_RDONLY | O_CLOEXEC, 0);
#endif
    if (dirfd < 0) return NULL;
    int kq = kqueue();
    if (kq < 0) { close(dirfd); return NULL; }
    struct kevent kev;
    EV_SET(&kev, dirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE |
           NOTE_RENAME | NOTE_LINK,
           0, NULL);
    if (kevent(kq, &kev, 1, NULL, 0, NULL) < 0) {
        close(kq);
        close(dirfd);
        return NULL;
    }
    AeFsWatch* w = (AeFsWatch*)aether_caps_malloc(sizeof(AeFsWatch));
    if (!w) { close(kq); close(dirfd); return NULL; }
    w->kq = kq;
    w->dirfd = dirfd;
    return w;
#elif defined(_WIN32)
    if (aether_sandbox_levels_here() > 0) {
        /* Inside an enforce block (#3751): the directory opened and its
         * final path verified, and its changes read from that handle. */
        HANDLE dir = (HANDLE)aether_sandbox_win_open_watched(path);
        if (dir == INVALID_HANDLE_VALUE) return NULL;
        AeFsWatch* w = (AeFsWatch*)aether_caps_malloc(sizeof(AeFsWatch));
        HANDLE ev = w ? CreateEventW(NULL, TRUE, FALSE, NULL) : NULL;
        if (!w || !ev) {
            if (w) aether_caps_free(w, sizeof(AeFsWatch));
            CloseHandle(dir);
            return NULL;
        }
        memset(w, 0, sizeof *w);
        w->h = INVALID_HANDLE_VALUE;
        w->dir = dir;
        w->ev = ev;
        if (ae_fs_watch_arm(w) != 0) {
            CloseHandle(ev);
            CloseHandle(dir);
            aether_caps_free(w, sizeof(AeFsWatch));
            return NULL;
        }
        return w;
    }
    const DWORD notify = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                         FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                         FILE_NOTIFY_CHANGE_ATTRIBUTES;
    size_t lb = 0;
    wchar_t* lw = fs_win_long(path, &lb);   /* past MAX_PATH: its long form, #3850 */
    HANDLE h = lw ? FindFirstChangeNotificationW(lw, FALSE, notify)
                  : FindFirstChangeNotificationA(path, FALSE, notify);
    if (lw) fs_win_long_free(lw, lb);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    AeFsWatch* w = (AeFsWatch*)aether_caps_malloc(sizeof(AeFsWatch));
    if (!w) { FindCloseChangeNotification(h); return NULL; }
    memset(w, 0, sizeof *w);
    w->h = h;
    w->dir = INVALID_HANDLE_VALUE;
    return w;
#else
    (void)path;
    return NULL;    /* no change-notification primitive on this platform */
#endif
}

int fs_watch_wait(void* watch, int timeout_ms) {
    if (!watch) return -1;
    AeFsWatch* w = (AeFsWatch*)watch;

#if defined(__linux__)
    struct pollfd pfd = { .fd = w->ifd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);   /* negative timeout = forever */
    if (pr < 0) return -1;
    if (pr == 0) return 0;
    /* Drain everything queued so one burst of changes reports once. The
     * fd is non-blocking; read until EAGAIN. */
    char drain[4096];
    while (read(w->ifd, drain, sizeof(drain)) > 0) { }
    return 1;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__) || defined(__DragonFly__)
    struct kevent ev;
    int n;
    if (timeout_ms < 0) {
        n = kevent(w->kq, NULL, 0, &ev, 1, NULL);
    } else {
        struct timespec ts = { timeout_ms / 1000,
                               (long)(timeout_ms % 1000) * 1000000L };
        n = kevent(w->kq, NULL, 0, &ev, 1, &ts);
    }
    if (n < 0) return -1;
    return n > 0 ? 1 : 0;   /* EV_CLEAR resets the state after delivery */
#elif defined(_WIN32)
    DWORD t = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    if (w->dir != INVALID_HANDLE_VALUE) {
        /* The verified directory: a completed read is a change; re-arm,
         * and drain what the burst queued, bounded as below. */
        DWORD wr = WaitForSingleObject(w->ev, t);
        if (wr == WAIT_TIMEOUT) return 0;
        if (wr != WAIT_OBJECT_0) return -1;
        for (int i = 0; i < 64; i++) {
            DWORD got = 0;
            if (!GetOverlappedResult(w->dir, &w->ov, &got, FALSE)) return -1;
            if (ae_fs_watch_arm(w) != 0) return -1;
            if (WaitForSingleObject(w->ev, 0) != WAIT_OBJECT_0) break;
        }
        return 1;
    }
    DWORD r = WaitForSingleObject(w->h, t);
    if (r == WAIT_OBJECT_0) {
        /* Re-arm, then drain whatever else the burst already queued.
         *
         * FindNextChangeNotification only re-arms; it does not discard
         * records the OS has queued behind the one we just consumed. A
         * single write raises several (FILE_NAME on create, plus SIZE and
         * LAST_WRITE on the write itself), so the next wait signalled again
         * for a change the caller had already been told about — the other
         * two backends promise the opposite. Linux drains the inotify fd
         * until EAGAIN and kqueue's EV_CLEAR resets on delivery, both so one
         * burst reports exactly once; this makes Windows agree.
         *
         * Bounded because, unlike a pipe that empties, this handle re-arms
         * instantly: a process writing continuously into the directory could
         * otherwise hold us here indefinitely. Hitting the cap is harmless —
         * it just means the next wait returns 1 again, the old behaviour. */
        for (int i = 0; i < 64; i++) {
            if (!FindNextChangeNotification(w->h)) return -1;
            if (WaitForSingleObject(w->h, 0) != WAIT_OBJECT_0) break;
        }
        return 1;
    }
    if (r == WAIT_TIMEOUT) return 0;
    return -1;
#else
    (void)timeout_ms;
    return -1;
#endif
}

void fs_watch_close(void* watch) {
    if (!watch) return;
    AeFsWatch* w = (AeFsWatch*)watch;
#if defined(__linux__)
    inotify_rm_watch(w->ifd, w->wd);
    close(w->ifd);
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__) || defined(__DragonFly__)
    close(w->kq);
    close(w->dirfd);
#elif defined(_WIN32)
    if (w->dir != INVALID_HANDLE_VALUE) {
        CancelIoEx(w->dir, &w->ov);
        DWORD got = 0;
        (void)GetOverlappedResult(w->dir, &w->ov, &got, TRUE);
        CloseHandle(w->dir);
        CloseHandle(w->ev);
    } else {
        FindCloseChangeNotification(w->h);
    }
#endif
    aether_caps_free(w, sizeof(AeFsWatch));
}

/* ===================================================================
 * Full stat, advisory locks, exclusive creation and descriptor ops
 * (nib-code ask aether-fs-stat-flock-exclusive).
 *
 * file_stat gives kind, size and a seconds mtime; a program that wants to
 * know whether a file changed since it last read it compares (inode, size,
 * mtime in ns), and one that replaces a file atomically copies its mode
 * onto the replacement. fs_stat_fill_raw reads all of them at once.
 *
 * The rest work on a descriptor, the same int std.io's fd_* calls take
 * (io.fd_write writes to one, io.fd_close closes it): a lock file opened
 * once and locked or unlocked with flock(2), a file created with O_EXCL
 * and a mode, and fchmod / fsync / ftruncate / fstat-size / pwrite on it.
 * On Windows the descriptor is a CRT one (_wopen), the lock is LockFileEx
 * over the whole file, and fchmod toggles the read-only attribute from the
 * owner-write bit as fs.chmod does.
 *
 * Every call returns the structured-error triple (value, KIND_*, message)
 * and records the raw errno (GetLastError on Windows) for
 * fs.last_os_error().
 * =================================================================== */

typedef struct {
    int64_t _0;
    int _1;
    const char* _2;
} _tuple_long_int_string;

#if !defined(_WIN32) && !defined(O_CLOEXEC)
#define O_CLOEXEC 0   /* a libc without it (an old WASI): the fd just stays inheritable */
#endif

/* Mirrors std/fs/module.ae's `struct Stat` field for field: two ints, then
 * six 64-bit fields, so there is no padding to disagree about. */
typedef struct {
    int     kind;
    int     mode;
    int64_t nlink;
    int64_t ino;
    int64_t dev;
    int64_t size;
    int64_t mtime_ns;
    int64_t allocated;   /* bytes on the disk: st_blocks * 512, or Windows' compressed size */
} AetherFsStat;

#if defined(__GNUC__) || defined(__clang__)
_Static_assert(sizeof(AetherFsStat) == 56, "AetherFsStat must match std.fs Stat");
#endif

/* The block std.fs's stat wrapper fills and copies out of. */
void* fs_stat_new_raw(void) { return calloc(1, sizeof(AetherFsStat)); }
void fs_stat_free_raw(void* p) { free(p); }

static _tuple_int_int_string aether_fs_iks_val(int value) {
    _tuple_int_int_string out = { value, aether_fs_errno_to_kind(0), "" };
    return out;
}

static _tuple_int_int_string aether_fs_iks_errno(const char* msg) {
    return aether_fs_iks_err(aether_fs_errno_to_kind(errno), msg);
}

/* fs.stat's error says why ("stat failed: Not a directory"), not only that
 * it failed. Borrowed, as fs.read's message is: valid until this thread's
 * next failed stat. */
#if defined(AETHER_NO_THREADING)
typedef struct { char msg[160]; } FsStatFail;
static const char s_stat_fail_key = 0;
#define s_stat_fail_msg (((FsStatFail*)fs_context_block(&s_stat_fail_key, sizeof(FsStatFail), NULL))->msg)
#else
static AETHER_FS_TLS char s_stat_fail_msg[160];
#endif

static _tuple_int_int_string aether_fs_stat_fail(int kind, const char* why) {
    snprintf(s_stat_fail_msg, sizeof s_stat_fail_msg, "stat failed: %s", why);
    return aether_fs_iks_err(kind, s_stat_fail_msg);
}

#ifdef _WIN32
#include <share.h>

/* GetLastError's code as a kind, recorded for fs.last_os_error(). */
static int aether_fs_win_kind(DWORD err) {
    aether_fs_note_os_error((int)err);
    switch (err) {
        case ERROR_SUCCESS:            return AETHER_FS_KIND_OK;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:      return AETHER_FS_KIND_NOT_FOUND;
        case ERROR_ACCESS_DENIED:      return AETHER_FS_KIND_PERMISSION_DENIED;
        /* Another process has the file open or locked: in use, not refused. */
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_BUSY:
        case ERROR_PATH_BUSY:
        case ERROR_DRIVE_LOCKED:       return AETHER_FS_KIND_BUSY;
        case ERROR_WRITE_PROTECT:      return AETHER_FS_KIND_READ_ONLY_FS;
        case ERROR_FILE_TOO_LARGE:     return AETHER_FS_KIND_FILE_TOO_BIG;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:     return AETHER_FS_KIND_EXISTS;
        case ERROR_INVALID_HANDLE:
        case ERROR_INVALID_PARAMETER:
        case ERROR_INVALID_NAME:       return AETHER_FS_KIND_INVALID;
        case ERROR_FILENAME_EXCED_RANGE: return AETHER_FS_KIND_NAME_TOO_LONG;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:   return AETHER_FS_KIND_NO_SPACE;
        case ERROR_DIRECTORY:          return AETHER_FS_KIND_NOT_DIR;
        case ERROR_CANT_RESOLVE_FILENAME: return AETHER_FS_KIND_LOOP;
        default:                       return AETHER_FS_KIND_IO;
    }
}

static _tuple_int_int_string aether_fs_iks_win(const char* msg) {
    return aether_fs_iks_err(aether_fs_win_kind(GetLastError()), msg);
}

/* fs.stat's failure with the system's own text for `err` ("The system
 * cannot find the path specified"), its line end and full stop dropped. */
static _tuple_int_int_string aether_fs_stat_fail_win(DWORD err) {
    int kind = aether_fs_win_kind(err);
    char why[128];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, err, 0, why, (DWORD)sizeof why, NULL);
    while (n > 0 && (why[n - 1] == '\r' || why[n - 1] == '\n' ||
                     why[n - 1] == ' ' || why[n - 1] == '.')) n--;
    if (n == 0) snprintf(why, sizeof why, "error %lu", (unsigned long)err);
    else why[n] = '\0';
    return aether_fs_stat_fail(kind, why);
}

/* The OS handle behind a CRT descriptor, or INVALID_HANDLE_VALUE. */
static HANDLE aether_fs_fd_handle(int fd) {
    if (fd < 0) return INVALID_HANDLE_VALUE;
    intptr_t h = _get_osfhandle(fd);
    return h == -1 ? INVALID_HANDLE_VALUE : (HANDLE)h;
}

/* FILETIME (100 ns ticks since 1601) to ns since the Unix epoch. */
static int64_t aether_fs_filetime_ns(FILETIME ft) {
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return ((int64_t)t - 116444736000000000LL) * 100;
}

#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000CL
#endif
#endif /* _WIN32 */

/* stat (follow != 0) or lstat into `out` (an AetherFsStat). Returns
 * (1, KIND_OK, "") or (0, KIND_*, msg); `out` is zeroed on failure. */
_tuple_int_int_string fs_stat_fill_raw(const char* path, int follow, void* out) {
    AetherFsStat* s = (AetherFsStat*)out;
    if (!s) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "stat: no Stat to fill");
    memset(s, 0, sizeof *s);
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "stat: null path");
    if (!aether_sandbox_check("fs_read", path)) {
        errno = EACCES;
        return aether_fs_iks_errno("stat: denied by the sandbox");
    }
#ifdef _WIN32
    size_t wbytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wbytes);
    if (!wpath) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "stat: bad path");
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, flags, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD werr = GetLastError();
        aether_caps_free(wpath, wbytes);
        return aether_fs_stat_fail_win(werr);
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        DWORD werr = GetLastError();
        CloseHandle(h);
        aether_caps_free(wpath, wbytes);
        return aether_fs_stat_fail_win(werr);
    }
    int is_link = 0;
    if (!follow && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO tag;
        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag))
            is_link = tag.ReparseTag == IO_REPARSE_TAG_SYMLINK;
    }
    CloseHandle(h);
    int is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    s->kind = is_link ? FS_STAT_KIND_SYMLINK : is_dir ? FS_STAT_KIND_DIR : FS_STAT_KIND_FILE;
    /* No POSIX mode on Windows: the CRT's stat model, read-only clears
     * the write bits, a directory is searchable. */
    s->mode = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
    if (is_dir) s->mode |= 0111;
    s->nlink = (int64_t)info.nNumberOfLinks;
    s->ino = (int64_t)(((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow);
    s->dev = (int64_t)info.dwVolumeSerialNumber;
    s->size = (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow);
    s->mtime_ns = aether_fs_filetime_ns(info.ftLastWriteTime);
    /* What the file takes on the disk: a sparse or compressed file's is
     * below its length. A folder, or a link described as itself, has none
     * to ask for. */
    if (!is_dir && !is_link) {
        DWORD high = 0;
        DWORD low = GetCompressedFileSizeW(wpath, &high);
        if (!(low == INVALID_FILE_SIZE && GetLastError() != NO_ERROR))
            s->allocated = (int64_t)(((uint64_t)high << 32) | low);
    }
    aether_caps_free(wpath, wbytes);
    return aether_fs_iks_val(1);
#else
    struct stat st;
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) {
        int err = errno;
        char why[128];
        return aether_fs_stat_fail(aether_fs_errno_to_kind(err),
                                   aether_fs_strerror(err, why, sizeof why));
    }
    if (S_ISREG(st.st_mode))       s->kind = FS_STAT_KIND_FILE;
    else if (S_ISDIR(st.st_mode))  s->kind = FS_STAT_KIND_DIR;
    else if (S_ISLNK(st.st_mode))  s->kind = FS_STAT_KIND_SYMLINK;
    else if (S_ISSOCK(st.st_mode)) s->kind = FS_STAT_KIND_SOCKET;
    else if (S_ISFIFO(st.st_mode)) s->kind = FS_STAT_KIND_FIFO;
    else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) s->kind = FS_STAT_KIND_DEVICE;
    else                           s->kind = FS_STAT_KIND_OTHER;
    s->mode = (int)(st.st_mode & 07777);
    s->nlink = (int64_t)st.st_nlink;
    s->ino = (int64_t)st.st_ino;
    s->dev = (int64_t)st.st_dev;
    s->size = (int64_t)st.st_size;
#if !defined(__wasi__)
    /* st_blocks counts 512-byte units on every Unix, whatever st_blksize. */
    s->allocated = (int64_t)st.st_blocks * 512;
#else
    s->allocated = (int64_t)st.st_size;
#endif
#if defined(__APPLE__)
    s->mtime_ns = (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#elif defined(__wasi__)
    s->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#else
    s->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
    return aether_fs_iks_val(1);
#endif
}

/* Open (creating, mode 0600, never truncating) a file to hold an advisory
 * lock on: (fd, KIND_OK, "") or (-1, KIND_*, msg). Read-write, so the
 * holder can also record something in it; close-on-exec. */
_tuple_int_int_string fs_lock_open_raw(const char* path) {
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "lock_open: null path");
    _tuple_int_int_string bad = { -1, 0, "" };
    /* Inside an enforce block the file needs fs_write, as it always has, and
     * is opened where it was checked (aether_sandbox_open, #3751); the
     * descriptor reads as well only where fs_read is granted too, since the
     * lock itself (flock, LockFileEx) takes a write-only one. */
    int rdwr = aether_sandbox_granted("fs_read", path);
#ifdef _WIN32
    if (aether_sandbox_levels_here() > 0) {
        int sfd = aether_sandbox_open(path, (rdwr ? _O_RDWR : _O_WRONLY) | _O_CREAT | _O_BINARY |
                                                _O_NOINHERIT, _S_IREAD | _S_IWRITE);
        if (sfd >= 0) return aether_fs_iks_val(sfd);
        bad._1 = aether_fs_errno_to_kind(errno);
        bad._2 = aether_sandbox_refused() ? "lock_open: denied by the sandbox" : "lock_open failed";
        return bad;
    }
    size_t wbytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wbytes);
    if (!wpath) { bad._1 = AETHER_FS_KIND_INVALID; bad._2 = "lock_open: bad path"; return bad; }
    int fd = -1;
    errno_t rc = _wsopen_s(&fd, wpath, _O_RDWR | _O_CREAT | _O_BINARY | _O_NOINHERIT,
                           _SH_DENYNO, _S_IREAD | _S_IWRITE);
    aether_caps_free(wpath, wbytes);
    if (rc != 0 || fd < 0) {
        bad._1 = aether_fs_errno_to_kind(errno ? errno : rc);
        bad._2 = "lock_open failed";
        return bad;
    }
    return aether_fs_iks_val(fd);
#elif defined(__wasi__)
    (void)path;
    (void)rdwr;
    bad._1 = AETHER_FS_KIND_UNAVAILABLE; bad._2 = "lock_open: no locks on WASI";
    return bad;
#else
    int fd = aether_sandbox_open(path, (rdwr ? O_RDWR : O_WRONLY) | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        bad._1 = aether_fs_errno_to_kind(errno);
        bad._2 = aether_sandbox_refused() ? "lock_open: denied by the sandbox" : "lock_open failed";
        return bad;
    }
    return aether_fs_iks_val(fd);
#endif
}

/* Try to take the whole-file advisory lock on `fd` without waiting:
 * exclusive (writer) when `exclusive` != 0, else shared. (1, OK, "") when
 * taken, (0, OK, "") when another holder has it, (0, KIND_*, msg) on an
 * error. Taking it again on the same fd converts the lock. */
_tuple_int_int_string fs_try_lock_raw(int fd, int exclusive) {
#ifdef _WIN32
    HANDLE h = aether_fs_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "try_lock: not an open descriptor");
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) return aether_fs_iks_val(1);
    DWORD err = GetLastError();
    if (err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING) {
        aether_fs_note_os_error((int)err);
        _tuple_int_int_string held = { 0, AETHER_FS_KIND_OK, "" };
        return held;
    }
    return aether_fs_iks_err(aether_fs_win_kind(err), "try_lock failed");
#elif defined(__wasi__)
    (void)fd; (void)exclusive;
    return aether_fs_iks_err(AETHER_FS_KIND_UNAVAILABLE, "try_lock: no locks on WASI");
#else
    for (;;) {
        if (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) return aether_fs_iks_val(1);
        if (errno == EINTR) continue;
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            s_last_os_error = errno;
            _tuple_int_int_string held = { 0, AETHER_FS_KIND_OK, "" };
            return held;
        }
        return aether_fs_iks_errno("try_lock failed");
    }
#endif
}

/* Release the lock try_lock took on `fd` (closing the fd releases it too). */
_tuple_int_int_string fs_unlock_raw(int fd) {
#ifdef _WIN32
    HANDLE h = aether_fs_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "unlock: not an open descriptor");
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    if (!UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov)) {
        DWORD err = GetLastError();
        /* Not locked: as flock(LOCK_UN) on an unlocked fd, not an error. */
        if (err == ERROR_NOT_LOCKED) { aether_fs_note_os_error((int)err); return aether_fs_iks_val(1); }
        return aether_fs_iks_err(aether_fs_win_kind(err), "unlock failed");
    }
    return aether_fs_iks_val(1);
#elif defined(__wasi__)
    (void)fd;
    return aether_fs_iks_err(AETHER_FS_KIND_UNAVAILABLE, "unlock: no locks on WASI");
#else
    while (flock(fd, LOCK_UN) != 0) {
        if (errno != EINTR) return aether_fs_iks_errno("unlock failed");
    }
    return aether_fs_iks_val(1);
#endif
}

/* Create `path` for writing, failing with KIND_EXISTS if anything (a
 * symlink included) is there: O_CREAT | O_EXCL, permission bits `mode`
 * (less the umask), close-on-exec. (fd, OK, "") or (-1, KIND_*, msg). */
_tuple_int_int_string fs_create_exclusive_raw(const char* path, int mode) {
    _tuple_int_int_string bad = { -1, 0, "" };
    if (!path) { bad._1 = AETHER_FS_KIND_INVALID; bad._2 = "create_exclusive: null path"; return bad; }
#ifdef _WIN32
    if (!aether_sandbox_check("fs_write", path)) {
        errno = EACCES;
        bad._1 = aether_fs_errno_to_kind(errno);
        bad._2 = "create_exclusive: denied by the sandbox";
        return bad;
    }
    size_t wbytes = 0;
    wchar_t* wpath = fs_win_wide(path, &wbytes);
    if (!wpath) { bad._1 = AETHER_FS_KIND_INVALID; bad._2 = "create_exclusive: bad path"; return bad; }
    int fd = -1;
    /* The owner-write bit decides read-only, as fs.chmod's does; the
     * descriptor itself is open for writing either way. */
    int pmode = (mode & 0200) ? (_S_IREAD | _S_IWRITE) : _S_IREAD;
    if (aether_sandbox_levels_here() > 0) {
        /* Made where it was checked: opened, its final path verified, and
         * removed through its handle when a swap sent it elsewhere (#3751). */
        aether_caps_free(wpath, wbytes);
        fd = aether_sandbox_open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, pmode);
        if (fd < 0) {
            bad._1 = aether_fs_errno_to_kind(errno);
            bad._2 = "create_exclusive failed";
            return bad;
        }
        return aether_fs_iks_val(fd);
    }
    errno_t rc = _wsopen_s(&fd, wpath, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                           _SH_DENYNO, pmode);
    aether_caps_free(wpath, wbytes);
    if (rc != 0 || fd < 0) {
        bad._1 = aether_fs_errno_to_kind(errno ? errno : rc);
        bad._2 = "create_exclusive failed";
        return bad;
    }
    return aether_fs_iks_val(fd);
#else
    /* fs_write on the new name, and it is made where it was checked (#3751). */
    int fd = aether_sandbox_open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 07777);
    if (fd < 0) {
        bad._1 = aether_fs_errno_to_kind(errno);
        bad._2 = aether_sandbox_refused() ? "create_exclusive: denied by the sandbox"
                                          : "create_exclusive failed";
        return bad;
    }
    return aether_fs_iks_val(fd);
#endif
}

/* Set the permission bits of the open file `fd` (on Windows the owner-write
 * bit toggles read-only, as fs.chmod does). */
_tuple_int_int_string fs_fchmod_raw(int fd, int mode) {
#ifdef _WIN32
    HANDLE h = aether_fs_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "fchmod: not an open descriptor");
    FILE_BASIC_INFO bi;
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof bi)) return aether_fs_iks_win("fchmod failed");
    DWORD attrs = bi.FileAttributes;
    if (mode & 0200) attrs &= ~(DWORD)FILE_ATTRIBUTE_READONLY;
    else attrs |= FILE_ATTRIBUTE_READONLY;
    if (attrs == 0) attrs = FILE_ATTRIBUTE_NORMAL;
    bi.FileAttributes = attrs;
    /* Zero leaves each time as it is. */
    bi.CreationTime.QuadPart = 0; bi.LastAccessTime.QuadPart = 0;
    bi.LastWriteTime.QuadPart = 0; bi.ChangeTime.QuadPart = 0;
    if (!SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi)) return aether_fs_iks_win("fchmod failed");
    return aether_fs_iks_val(1);
#elif defined(__wasi__)
    (void)fd; (void)mode;
    return aether_fs_iks_err(AETHER_FS_KIND_UNAVAILABLE, "fchmod: no permission bits on WASI");
#else
    if (fchmod(fd, (mode_t)(mode & 07777)) != 0) return aether_fs_iks_errno("fchmod failed");
    return aether_fs_iks_val(1);
#endif
}

/* Flush the open file `fd` to the device: aether_fs_sync_fd (F_FULLFSYNC on
 * macOS, fsync(2) elsewhere), _commit on Windows. */
_tuple_int_int_string fs_fd_fsync_raw(int fd) {
#ifdef _WIN32
    if (aether_fs_fd_handle(fd) == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "fd_fsync: not an open descriptor");
    if (_commit(fd) != 0) return aether_fs_iks_errno("fd_fsync failed");
#else
    if (aether_fs_sync_fd(fd) != 0) return aether_fs_iks_errno("fd_fsync failed");
#endif
    return aether_fs_iks_val(1);
}

/* Cut or extend the open file `fd` to `length` bytes. */
_tuple_int_int_string fs_fd_truncate_raw(int fd, int64_t length) {
    if (length < 0) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "fd_truncate: negative length");
#ifdef _WIN32
    if (aether_fs_fd_handle(fd) == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "fd_truncate: not an open descriptor");
    errno_t rc = _chsize_s(fd, length);
    if (rc != 0) { errno = rc; return aether_fs_iks_errno("fd_truncate failed"); }
#else
    while (ftruncate(fd, (off_t)length) != 0) {
        if (errno != EINTR) return aether_fs_iks_errno("fd_truncate failed");
    }
#endif
    return aether_fs_iks_val(1);
}

/* The size of the open file `fd` in bytes: (size, OK, "") or
 * (-1, KIND_*, msg). */
_tuple_long_int_string fs_fd_size_raw(int fd) {
    _tuple_long_int_string out = { -1, 0, "" };
#ifdef _WIN32
    HANDLE h = aether_fs_fd_handle(fd);
    LARGE_INTEGER sz;
    if (h == INVALID_HANDLE_VALUE || !GetFileSizeEx(h, &sz)) {
        out._1 = aether_fs_win_kind(h == INVALID_HANDLE_VALUE ? ERROR_INVALID_HANDLE : GetLastError());
        out._2 = "fd_size failed";
        return out;
    }
    out._0 = (int64_t)sz.QuadPart;
#else
    struct stat st;
    if (fstat(fd, &st) != 0) {
        out._1 = aether_fs_errno_to_kind(errno);
        out._2 = "fd_size failed";
        return out;
    }
    out._0 = (int64_t)st.st_size;
#endif
    out._1 = aether_fs_errno_to_kind(0);
    return out;
}

/* Write all `length` bytes of `data` at `offset` in the open file `fd`,
 * without moving its file position (pwrite(2); on Windows an OVERLAPPED
 * WriteFile, which does move it). (bytes, OK, "") or (written so far,
 * KIND_*, msg); the count saturates at INT_MAX. */
_tuple_int_int_string fs_fd_pwrite_raw(int fd, const char* data, int length, int64_t offset) {
    if (length < 0 || offset < 0 || (!data && length > 0))
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "fd_pwrite_all: bad arguments");
    int64_t total = 0;
#ifdef _WIN32
    HANDLE h = aether_fs_fd_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return aether_fs_iks_err(aether_fs_win_kind(ERROR_INVALID_HANDLE), "fd_pwrite_all: not an open descriptor");
    while (total < length) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        uint64_t at = (uint64_t)(offset + total);
        ov.Offset = (DWORD)(at & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(at >> 32);
        DWORD w = 0;
        if (!WriteFile(h, data + total, (DWORD)(length - total), &w, &ov))
            return aether_fs_iks_err_partial(total, aether_fs_win_kind(GetLastError()), "fd_pwrite_all failed");
        if (w == 0) return aether_fs_iks_err_partial(total, AETHER_FS_KIND_IO, "fd_pwrite_all: wrote nothing");
        total += w;
    }
#else
    while (total < length) {
        ssize_t w = pwrite(fd, data + total, (size_t)(length - total), (off_t)(offset + total));
        if (w < 0) {
            if (errno == EINTR) continue;
            return aether_fs_iks_err_partial(total, aether_fs_errno_to_kind(errno), "fd_pwrite_all failed");
        }
        if (w == 0) return aether_fs_iks_err_partial(total, AETHER_FS_KIND_IO, "fd_pwrite_all: wrote nothing");
        total += w;
    }
#endif
    return aether_fs_iks_ok(total);
}

/* ---- Extended attributes (Grove: tags that survive a rename) ----
 *
 * fs.getxattr / setxattr / removexattr / listxattr. A name is in the user
 * namespace on every platform, so one name works everywhere:
 *   Linux                      getxattr(2) and friends; "user." is put in
 *                              front of a name that has no namespace of its
 *                              own (user., trusted., security., system.), and
 *                              taken off what listxattr reports for user.
 *   macOS                      getxattr(2) with position 0; one namespace, so
 *                              a name is used as given ("com.apple.*" too).
 *   FreeBSD, NetBSD, DragonFly extattr_*_file(2), EXTATTR_NAMESPACE_USER; a
 *                              leading "user." is taken off.
 *   Windows                    NTFS alternate data streams: the value of
 *                              `name` is the stream `path:name`; a leading
 *                              "user." is taken off. A volume without streams
 *                              (FAT, exFAT) is KIND_NOT_SUPPORTED.
 *   anything else (OpenBSD)    KIND_NOT_SUPPORTED.
 * Symlinks are followed, as stat and chmod follow them. A value is bytes,
 * read back as a length-aware string (embedded NULs survive).
 *
 * Under a sandbox level the file is opened through the sandbox (fs_read on
 * what the path resolves to) and the attribute is read or changed through
 * that descriptor or handle, so nothing swapped in after the check is
 * reached; a change also needs fs_write on the path. With no level in force
 * each call is the plain call by name. */

/* A header a toolchain does not ship leaves the platform without them (zig's
 * macOS headers for a cross build have no sys/xattr.h): the calls then say
 * KIND_NOT_SUPPORTED rather than the build failing. */
#if defined(__has_include)
#define AE_XATTR_HAS(h) __has_include(h)
#else
#define AE_XATTR_HAS(h) 1
#endif
#if defined(__linux__) && AE_XATTR_HAS(<sys/xattr.h>)
#include <sys/xattr.h>
#define AE_XATTR_LINUX 1
#elif defined(__APPLE__) && AE_XATTR_HAS(<sys/xattr.h>)
#include <sys/xattr.h>
#define AE_XATTR_APPLE 1
#elif (defined(__FreeBSD__) || defined(__NetBSD__) || defined(__DragonFly__)) && \
    AE_XATTR_HAS(<sys/extattr.h>)
#include <sys/extattr.h>
#define AE_XATTR_EXTATTR 1
#endif

/* The largest value read back: past it the read fails with
 * KIND_FILE_TOO_BIG instead of allocating without bound. */
#define AE_XATTR_MAX_VALUE (64u * 1024u * 1024u)

typedef struct { const char* _0; int _1; const char* _2; } _ae_xattr_sks;
typedef struct { void* _0; int _1; const char* _2; } _ae_xattr_pks;

static const char* ae_xattr_kind_text(int kind) {
    switch (kind) {
        case AETHER_FS_KIND_NO_ATTR:       return "no such attribute";
        case AETHER_FS_KIND_NOT_SUPPORTED: return "extended attributes are not supported here";
        default:                           return aether_fs_kind_text(kind);
    }
}

static _ae_xattr_sks ae_xattr_sks_err(int kind, const char* msg) {
    _ae_xattr_sks out = { (const char*)string_empty(), kind, msg };
    return out;
}

static _ae_xattr_pks ae_xattr_pks_err(int kind, const char* msg) {
    _ae_xattr_pks out = { NULL, kind, msg };
    return out;
}

#if defined(_WIN32) || defined(AE_XATTR_LINUX) || defined(AE_XATTR_APPLE) || defined(AE_XATTR_EXTATTR)
static DirList* ae_xattr_list_new(void) {
    DirList* l = (DirList*)aether_caps_malloc(sizeof(DirList));
    if (!l) return NULL;
    l->entries = NULL;
    l->count = 0;
    l->capacity = 0;
    l->kinds = NULL;
    return l;
}

/* Append `n` bytes of `name` (no NUL needed). 0 when out of memory. */
static int ae_xattr_list_add(DirList* l, const char* name, size_t n) {
    char** grown = (char**)aether_caps_realloc(l->entries, (size_t)l->capacity * sizeof(char*),
                                               (size_t)(l->count + 1) * sizeof(char*));
    if (!grown) return 0;
    l->entries = grown;
    l->capacity = l->count + 1;
    char* copy = (char*)aether_caps_malloc(n + 1);
    if (!copy) return 0;
    memcpy(copy, name, n);
    copy[n] = '\0';
    l->entries[l->count++] = copy;
    return 1;
}

/* The name the user wrote without a leading "user." (macOS, BSD, Windows). */
static const char* ae_xattr_bare(const char* name) {
    return strncmp(name, "user.", 5) == 0 ? name + 5 : name;
}

/* A name is non-empty and carries no NUL-less surprises the platforms
 * refuse differently; Windows refuses what a stream name cannot hold. */
static int ae_xattr_name_ok(const char* name) {
    if (!name || !*name) return 0;
    const char* b = ae_xattr_bare(name);
    if (!*b) return 0;
#ifdef _WIN32
    for (const char* p = b; *p; p++)
        if (*p == ':' || *p == '\\' || *p == '/' || (unsigned char)*p < 32) return 0;
#endif
    return 1;
}

#endif

#if defined(AE_XATTR_LINUX)
/* "user." in front of a name that has no namespace of its own. Caller frees
 * with free(). NULL when out of memory. */
static char* ae_xattr_linux_name(const char* name) {
    static const char* const ns[] = { "user.", "trusted.", "security.", "system." };
    for (size_t i = 0; i < sizeof ns / sizeof ns[0]; i++)
        if (strncmp(name, ns[i], strlen(ns[i])) == 0) return strdup(name);
    size_t n = strlen(name);
    char* out = (char*)malloc(n + 6);
    if (!out) return NULL;
    memcpy(out, "user.", 5);
    memcpy(out + 5, name, n + 1);
    return out;
}
#endif

#if !defined(_WIN32) && (defined(AE_XATTR_LINUX) || defined(AE_XATTR_APPLE) || defined(AE_XATTR_EXTATTR))
static int ae_xattr_errno_kind(int err) {
#ifdef ENOATTR
    if (err == ENOATTR) { (void)aether_fs_errno_to_kind(err); return AETHER_FS_KIND_NO_ATTR; }
#endif
#ifdef ENODATA
    if (err == ENODATA) { (void)aether_fs_errno_to_kind(err); return AETHER_FS_KIND_NO_ATTR; }
#endif
#ifdef ENOTSUP
    if (err == ENOTSUP) { (void)aether_fs_errno_to_kind(err); return AETHER_FS_KIND_NOT_SUPPORTED; }
#endif
#if defined(EOPNOTSUPP) && (!defined(ENOTSUP) || EOPNOTSUPP != ENOTSUP)
    if (err == EOPNOTSUPP) { (void)aether_fs_errno_to_kind(err); return AETHER_FS_KIND_NOT_SUPPORTED; }
#endif
#ifdef E2BIG
    if (err == E2BIG) { (void)aether_fs_errno_to_kind(err); return AETHER_FS_KIND_FILE_TOO_BIG; }
#endif
    return aether_fs_errno_to_kind(err);
}

/* -1 when the call is to be made by name (no sandbox level here), else a
 * descriptor opened through the sandbox: fs_read on what `path` resolves
 * to, and fs_write on `path` too when `write`. -2 when refused or failed,
 * with *kind set and *msg saying why. */
static int ae_xattr_open(const char* path, int write, int* kind, const char** msg) {
    if (aether_sandbox_levels_here() == 0) return -1;
    if (write && !aether_sandbox_check("fs_write", path)) {
        *kind = AETHER_FS_KIND_PERMISSION_DENIED;
        *msg = "sandbox: cannot change path";
        return -2;
    }
    int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOCTTY
    flags |= O_NOCTTY;
#endif
    int fd = aether_sandbox_open(path, flags, 0);
    if (fd < 0) {
        int refused = aether_sandbox_refused();
        *kind = refused ? AETHER_FS_KIND_PERMISSION_DENIED : ae_xattr_errno_kind(errno);
        *msg = refused ? "sandbox: cannot read path" : ae_xattr_kind_text(*kind);
        return -2;
    }
    return fd;
}

/* The size of `name`'s value, or the bytes read into `buf` (`cap` long), by
 * name or through `fd`; -1 with errno on a failure. */
static ssize_t ae_xattr_get_os(const char* path, int fd, const char* name, void* buf, size_t cap) {
#if defined(AE_XATTR_LINUX)
    return fd >= 0 ? fgetxattr(fd, name, buf, cap) : getxattr(path, name, buf, cap);
#elif defined(AE_XATTR_APPLE)
    return fd >= 0 ? fgetxattr(fd, name, buf, cap, 0, 0) : getxattr(path, name, buf, cap, 0, 0);
#else
    return fd >= 0 ? extattr_get_fd(fd, EXTATTR_NAMESPACE_USER, name, buf, cap)
                   : extattr_get_file(path, EXTATTR_NAMESPACE_USER, name, buf, cap);
#endif
}

static int ae_xattr_set_os(const char* path, int fd, const char* name, const void* v, size_t n) {
#if defined(AE_XATTR_LINUX)
    return fd >= 0 ? fsetxattr(fd, name, v, n, 0) : setxattr(path, name, v, n, 0);
#elif defined(AE_XATTR_APPLE)
    return fd >= 0 ? fsetxattr(fd, name, v, n, 0, 0) : setxattr(path, name, v, n, 0, 0);
#else
    ssize_t w = fd >= 0 ? extattr_set_fd(fd, EXTATTR_NAMESPACE_USER, name, v, n)
                        : extattr_set_file(path, EXTATTR_NAMESPACE_USER, name, v, n);
    if (w < 0) return -1;
    if ((size_t)w != n) { errno = EIO; return -1; }
    return 0;
#endif
}

static int ae_xattr_remove_os(const char* path, int fd, const char* name) {
#if defined(AE_XATTR_LINUX)
    return fd >= 0 ? fremovexattr(fd, name) : removexattr(path, name);
#elif defined(AE_XATTR_APPLE)
    return fd >= 0 ? fremovexattr(fd, name, 0) : removexattr(path, name, 0);
#else
    return fd >= 0 ? extattr_delete_fd(fd, EXTATTR_NAMESPACE_USER, name)
                   : extattr_delete_file(path, EXTATTR_NAMESPACE_USER, name);
#endif
}

static ssize_t ae_xattr_list_os(const char* path, int fd, char* buf, size_t cap) {
#if defined(AE_XATTR_LINUX)
    return fd >= 0 ? flistxattr(fd, buf, cap) : listxattr(path, buf, cap);
#elif defined(AE_XATTR_APPLE)
    return fd >= 0 ? flistxattr(fd, buf, cap, 0) : listxattr(path, buf, cap, 0);
#else
    return fd >= 0 ? extattr_list_fd(fd, EXTATTR_NAMESPACE_USER, buf, cap)
                   : extattr_list_file(path, EXTATTR_NAMESPACE_USER, buf, cap);
#endif
}

/* The name the OS call takes. Caller frees with free(). */
static char* ae_xattr_os_name(const char* name) {
#if defined(AE_XATTR_LINUX)
    return ae_xattr_linux_name(name);
#else
    return strdup(ae_xattr_bare(name));
#endif
}

_ae_xattr_sks fs_getxattr_raw(const char* path, const char* name) {
    s_last_os_error = 0;
    if (!path) return ae_xattr_sks_err(AETHER_FS_KIND_INVALID, "null path");
    if (!ae_xattr_name_ok(name)) return ae_xattr_sks_err(AETHER_FS_KIND_INVALID, "invalid attribute name");
    int kind = AETHER_FS_KIND_OK;
    const char* why = NULL;
    int fd = ae_xattr_open(path, 0, &kind, &why);
    if (fd == -2) return ae_xattr_sks_err(kind, why);
    char* os_name = ae_xattr_os_name(name);
    if (!os_name) {
        if (fd >= 0) close(fd);
        return ae_xattr_sks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    }
    /* Ask the size, then read; a value that grew between the two is asked
     * again (ERANGE). */
    char* buf = NULL;
    ssize_t got = -1;
    for (int tries = 0; tries < 8; tries++) {
        ssize_t want = ae_xattr_get_os(path, fd, os_name, NULL, 0);
        if (want < 0) break;
        if ((size_t)want > AE_XATTR_MAX_VALUE) { errno = E2BIG; break; }
        free(buf);
        buf = (char*)malloc((size_t)want + 1);
        if (!buf) { errno = ENOMEM; break; }
        got = ae_xattr_get_os(path, fd, os_name, buf, (size_t)want);
        if (got >= 0 || errno != ERANGE) break;
    }
    int err = errno;
    free(os_name);
    if (fd >= 0) close(fd);
    if (got < 0) {
        free(buf);
        int k = err == ENOMEM ? AETHER_FS_KIND_NO_SPACE : ae_xattr_errno_kind(err);
        return ae_xattr_sks_err(k, ae_xattr_kind_text(k));
    }
    AetherString* s = string_new_with_length(buf ? buf : "", (size_t)got);
    free(buf);
    if (!s) return ae_xattr_sks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    _ae_xattr_sks out = { (const char*)s, AETHER_FS_KIND_OK, "" };
    return out;
}

static _tuple_int_int_string ae_xattr_change(const char* path, const char* name,
                                             const char* value, int len, int remove) {
    s_last_os_error = 0;
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    if (!ae_xattr_name_ok(name)) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "invalid attribute name");
    if (!remove && (len < 0 || (len > 0 && !value)))
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "invalid value");
    int kind = AETHER_FS_KIND_OK;
    const char* why = NULL;
    int fd = ae_xattr_open(path, 1, &kind, &why);
    if (fd == -2) return aether_fs_iks_err(kind, why);
    char* os_name = ae_xattr_os_name(name);
    if (!os_name) {
        if (fd >= 0) close(fd);
        return aether_fs_iks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    }
    int rc = remove ? ae_xattr_remove_os(path, fd, os_name)
                    : ae_xattr_set_os(path, fd, os_name, len ? value : "", (size_t)len);
    int err = errno;
    free(os_name);
    if (fd >= 0) close(fd);
    if (rc < 0) {
        int k = ae_xattr_errno_kind(err);
        return aether_fs_iks_err(k, ae_xattr_kind_text(k));
    }
    _tuple_int_int_string out = { 1, AETHER_FS_KIND_OK, "" };
    return out;
}

_tuple_int_int_string fs_setxattr_raw(const char* path, const char* name, const char* value, int len) {
    return ae_xattr_change(path, name, value, len, 0);
}

_tuple_int_int_string fs_removexattr_raw(const char* path, const char* name) {
    return ae_xattr_change(path, name, NULL, 0, 1);
}

_ae_xattr_pks fs_listxattr_raw(const char* path) {
    s_last_os_error = 0;
    if (!path) return ae_xattr_pks_err(AETHER_FS_KIND_INVALID, "null path");
    int kind = AETHER_FS_KIND_OK;
    const char* why = NULL;
    int fd = ae_xattr_open(path, 0, &kind, &why);
    if (fd == -2) return ae_xattr_pks_err(kind, why);
    char* buf = NULL;
    ssize_t got = -1;
    for (int tries = 0; tries < 8; tries++) {
        ssize_t want = ae_xattr_list_os(path, fd, NULL, 0);
        if (want < 0) break;
        if ((size_t)want > AE_XATTR_MAX_VALUE) { errno = E2BIG; break; }
        free(buf);
        buf = (char*)malloc((size_t)want + 1);
        if (!buf) { errno = ENOMEM; break; }
        got = ae_xattr_list_os(path, fd, buf, (size_t)want);
        if (got >= 0 || errno != ERANGE) break;
    }
    int err = errno;
    if (fd >= 0) close(fd);
    if (got < 0) {
        free(buf);
        int k = err == ENOMEM ? AETHER_FS_KIND_NO_SPACE : ae_xattr_errno_kind(err);
        return ae_xattr_pks_err(k, ae_xattr_kind_text(k));
    }
    DirList* l = ae_xattr_list_new();
    if (!l) { free(buf); return ae_xattr_pks_err(AETHER_FS_KIND_NO_SPACE, "out of memory"); }
    int ok = 1;
#if defined(AE_XATTR_EXTATTR)
    /* Each entry is a length byte and that many bytes, no NUL. */
    for (ssize_t i = 0; ok && i < got; ) {
        size_t n = (unsigned char)buf[i];
        if ((ssize_t)(i + 1 + n) > got) break;
        ok = ae_xattr_list_add(l, buf + i + 1, n);
        i += 1 + (ssize_t)n;
    }
#else
    /* NUL-terminated names, one after another. */
    for (ssize_t i = 0; ok && i < got; ) {
        size_t n = strnlen(buf + i, (size_t)(got - i));
        const char* nm = buf + i;
#if defined(AE_XATTR_LINUX)
        /* The user namespace only, as the names were set: without "user.". */
        if (n > 5 && strncmp(nm, "user.", 5) == 0) ok = ae_xattr_list_add(l, nm + 5, n - 5);
#else
        if (n > 0) ok = ae_xattr_list_add(l, nm, n);
#endif
        i += (ssize_t)n + 1;
    }
#endif
    free(buf);
    if (!ok) {
        dir_list_free(l);
        return ae_xattr_pks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    }
    _ae_xattr_pks out = { l, AETHER_FS_KIND_OK, "" };
    return out;
}

#elif defined(_WIN32)
/* `path:name` as a wide path. Caller frees with aether_caps_free(*bytes). */
static wchar_t* ae_xattr_stream_path(const char* path, const char* name, size_t* bytes) {
    const char* b = ae_xattr_bare(name);
    size_t pn = strlen(path), bn = strlen(b);
    char* joined = (char*)malloc(pn + bn + 2);
    if (!joined) return NULL;
    memcpy(joined, path, pn);
    joined[pn] = ':';
    memcpy(joined + pn + 1, b, bn + 1);
    wchar_t* w = fs_win_wide(joined, bytes);
    free(joined);
    return w;
}

static int ae_xattr_win_kind(DWORD err) {
    if (err == ERROR_INVALID_NAME || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_PARAMETER ||
        err == ERROR_INVALID_FUNCTION) {
        aether_fs_note_os_error((int)err);
        return AETHER_FS_KIND_NOT_SUPPORTED;
    }
    return aether_fs_win_kind(err);
}

/* What the file `path` is: 1 there, 0 missing (*kind set), -1 refused. */
static int ae_xattr_win_base(const char* path, int write, int* kind) {
    if (aether_sandbox_levels_here() != 0) {
        HANDLE h = (HANDLE)aether_sandbox_win_open(path, FILE_READ_ATTRIBUTES, 0, 0,
                                                   write ? AETHER_ACCESS_WRITE : AETHER_ACCESS_READ);
        if (h == INVALID_HANDLE_VALUE) {
            *kind = aether_sandbox_refused() ? AETHER_FS_KIND_PERMISSION_DENIED
                                             : ae_xattr_win_kind(GetLastError());
            return aether_sandbox_refused() ? -1 : 0;
        }
        CloseHandle(h);
        return 1;
    }
    size_t bytes = 0;
    wchar_t* w = fs_win_wide(path, &bytes);
    if (!w) { *kind = AETHER_FS_KIND_NO_SPACE; return 0; }
    DWORD a = GetFileAttributesW(w);
    DWORD err = GetLastError();
    aether_caps_free(w, bytes);
    if (a == INVALID_FILE_ATTRIBUTES) { *kind = ae_xattr_win_kind(err); return 0; }
    return 1;
}

_ae_xattr_sks fs_getxattr_raw(const char* path, const char* name) {
    s_last_os_error = 0;
    if (!path) return ae_xattr_sks_err(AETHER_FS_KIND_INVALID, "null path");
    if (!ae_xattr_name_ok(name)) return ae_xattr_sks_err(AETHER_FS_KIND_INVALID, "invalid attribute name");
    int kind = AETHER_FS_KIND_OK;
    int base = ae_xattr_win_base(path, 0, &kind);
    if (base < 0) return ae_xattr_sks_err(kind, "sandbox: cannot read path");
    if (base == 0) return ae_xattr_sks_err(kind, ae_xattr_kind_text(kind));
    size_t bytes = 0;
    wchar_t* w = ae_xattr_stream_path(path, name, &bytes);
    if (!w) return ae_xattr_sks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD err = GetLastError();
    aether_caps_free(w, bytes);
    if (h == INVALID_HANDLE_VALUE) {
        int k = (err == ERROR_FILE_NOT_FOUND) ? AETHER_FS_KIND_NO_ATTR : ae_xattr_win_kind(err);
        if (k == AETHER_FS_KIND_NO_ATTR) aether_fs_note_os_error((int)err);
        return ae_xattr_sks_err(k, ae_xattr_kind_text(k));
    }
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size)) {
        int k = ae_xattr_win_kind(GetLastError());
        CloseHandle(h);
        return ae_xattr_sks_err(k, ae_xattr_kind_text(k));
    }
    if (size.QuadPart > (LONGLONG)AE_XATTR_MAX_VALUE) {
        CloseHandle(h);
        return ae_xattr_sks_err(AETHER_FS_KIND_FILE_TOO_BIG, ae_xattr_kind_text(AETHER_FS_KIND_FILE_TOO_BIG));
    }
    size_t n = (size_t)size.QuadPart;
    char* buf = (char*)malloc(n + 1);
    if (!buf) { CloseHandle(h); return ae_xattr_sks_err(AETHER_FS_KIND_NO_SPACE, "out of memory"); }
    size_t at = 0;
    while (at < n) {
        DWORD r = 0;
        if (!ReadFile(h, buf + at, (DWORD)(n - at), &r, NULL)) {
            int k = ae_xattr_win_kind(GetLastError());
            free(buf);
            CloseHandle(h);
            return ae_xattr_sks_err(k, ae_xattr_kind_text(k));
        }
        if (r == 0) break;
        at += r;
    }
    CloseHandle(h);
    AetherString* s = string_new_with_length(buf, at);
    free(buf);
    if (!s) return ae_xattr_sks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    _ae_xattr_sks out = { (const char*)s, AETHER_FS_KIND_OK, "" };
    return out;
}

static _tuple_int_int_string ae_xattr_change(const char* path, const char* name,
                                             const char* value, int len, int remove) {
    s_last_os_error = 0;
    if (!path) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "null path");
    if (!ae_xattr_name_ok(name)) return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "invalid attribute name");
    if (!remove && (len < 0 || (len > 0 && !value)))
        return aether_fs_iks_err(AETHER_FS_KIND_INVALID, "invalid value");
    int kind = AETHER_FS_KIND_OK;
    int base = ae_xattr_win_base(path, 1, &kind);
    if (base < 0) return aether_fs_iks_err(kind, "sandbox: cannot change path");
    if (base == 0) return aether_fs_iks_err(kind, ae_xattr_kind_text(kind));
    size_t bytes = 0;
    wchar_t* w = ae_xattr_stream_path(path, name, &bytes);
    if (!w) return aether_fs_iks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    if (remove) {
        BOOL ok = DeleteFileW(w);
        DWORD err = GetLastError();
        aether_caps_free(w, bytes);
        if (!ok) {
            int k = (err == ERROR_FILE_NOT_FOUND) ? AETHER_FS_KIND_NO_ATTR : ae_xattr_win_kind(err);
            if (k == AETHER_FS_KIND_NO_ATTR) aether_fs_note_os_error((int)err);
            return aether_fs_iks_err(k, ae_xattr_kind_text(k));
        }
        _tuple_int_int_string out = { 1, AETHER_FS_KIND_OK, "" };
        return out;
    }
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_ALWAYS, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD err = GetLastError();
    aether_caps_free(w, bytes);
    if (h == INVALID_HANDLE_VALUE) {
        int k = ae_xattr_win_kind(err);
        return aether_fs_iks_err(k, ae_xattr_kind_text(k));
    }
    int at = 0;
    while (at < len) {
        DWORD wr = 0;
        if (!WriteFile(h, value + at, (DWORD)(len - at), &wr, NULL) || wr == 0) {
            int k = ae_xattr_win_kind(GetLastError());
            CloseHandle(h);
            return aether_fs_iks_err(k, ae_xattr_kind_text(k));
        }
        at += (int)wr;
    }
    CloseHandle(h);
    _tuple_int_int_string out = { 1, AETHER_FS_KIND_OK, "" };
    return out;
}

_tuple_int_int_string fs_setxattr_raw(const char* path, const char* name, const char* value, int len) {
    return ae_xattr_change(path, name, value, len, 0);
}

_tuple_int_int_string fs_removexattr_raw(const char* path, const char* name) {
    return ae_xattr_change(path, name, NULL, 0, 1);
}

_ae_xattr_pks fs_listxattr_raw(const char* path) {
    s_last_os_error = 0;
    if (!path) return ae_xattr_pks_err(AETHER_FS_KIND_INVALID, "null path");
    /* The streams through a handle: opened through the sandbox when a level
     * is in force, so the listing is of what the check saw. */
    HANDLE h;
    if (aether_sandbox_levels_here() != 0) {
        h = (HANDLE)aether_sandbox_win_open(path, FILE_READ_ATTRIBUTES, 0, 0, AETHER_ACCESS_READ);
        if (h == INVALID_HANDLE_VALUE && aether_sandbox_refused())
            return ae_xattr_pks_err(AETHER_FS_KIND_PERMISSION_DENIED, "sandbox: cannot read path");
    } else {
        size_t bytes = 0;
        wchar_t* w = fs_win_wide(path, &bytes);
        if (!w) return ae_xattr_pks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
        h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        DWORD e = GetLastError();
        aether_caps_free(w, bytes);
        SetLastError(e);
    }
    if (h == INVALID_HANDLE_VALUE) {
        int k = ae_xattr_win_kind(GetLastError());
        return ae_xattr_pks_err(k, ae_xattr_kind_text(k));
    }
    size_t cap = 4096;
    unsigned char* buf = NULL;
    BOOL ok = FALSE;
    DWORD err = 0;
    for (int tries = 0; tries < 12; tries++) {
        free(buf);
        buf = (unsigned char*)malloc(cap);
        if (!buf) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
        ok = GetFileInformationByHandleEx(h, FileStreamInfo, buf, (DWORD)cap);
        if (ok) break;
        err = GetLastError();
        if (err != ERROR_MORE_DATA || cap >= AE_XATTR_MAX_VALUE) break;
        cap *= 2;
    }
    CloseHandle(h);
    DirList* l = ae_xattr_list_new();
    if (!l) { free(buf); return ae_xattr_pks_err(AETHER_FS_KIND_NO_SPACE, "out of memory"); }
    if (!ok) {
        free(buf);
        /* A directory with no named streams, or a volume without them,
         * reports ERROR_HANDLE_EOF: nothing to list. */
        if (err == ERROR_HANDLE_EOF) {
            _ae_xattr_pks out = { l, AETHER_FS_KIND_OK, "" };
            return out;
        }
        dir_list_free(l);
        int k = err == ERROR_NOT_ENOUGH_MEMORY ? AETHER_FS_KIND_NO_SPACE : ae_xattr_win_kind(err);
        return ae_xattr_pks_err(k, ae_xattr_kind_text(k));
    }
    int good = 1;
    for (FILE_STREAM_INFO* fi = (FILE_STREAM_INFO*)buf; good; ) {
        /* ":name:$DATA"; the file's own data is "::$DATA". */
        int wn = (int)(fi->StreamNameLength / sizeof(WCHAR));
        const WCHAR* sn = fi->StreamName;
        if (wn > 7 && sn[0] == L':' && wcsncmp(sn + wn - 6, L":$DATA", 6) == 0 && sn[1] != L':') {
            int u = WideCharToMultiByte(CP_UTF8, 0, sn + 1, wn - 7, NULL, 0, NULL, NULL);
            char* nm = u > 0 ? (char*)malloc((size_t)u) : NULL;
            if (nm && WideCharToMultiByte(CP_UTF8, 0, sn + 1, wn - 7, nm, u, NULL, NULL) == u)
                good = ae_xattr_list_add(l, nm, (size_t)u);
            free(nm);
        }
        if (fi->NextEntryOffset == 0) break;
        fi = (FILE_STREAM_INFO*)((unsigned char*)fi + fi->NextEntryOffset);
    }
    free(buf);
    if (!good) {
        dir_list_free(l);
        return ae_xattr_pks_err(AETHER_FS_KIND_NO_SPACE, "out of memory");
    }
    _ae_xattr_pks out = { l, AETHER_FS_KIND_OK, "" };
    return out;
}

#else
/* No extended attributes on this platform (OpenBSD, others). */
_ae_xattr_sks fs_getxattr_raw(const char* path, const char* name) {
    (void)path; (void)name;
    return ae_xattr_sks_err(AETHER_FS_KIND_NOT_SUPPORTED, ae_xattr_kind_text(AETHER_FS_KIND_NOT_SUPPORTED));
}
_tuple_int_int_string fs_setxattr_raw(const char* path, const char* name, const char* value, int len) {
    (void)path; (void)name; (void)value; (void)len;
    return aether_fs_iks_err(AETHER_FS_KIND_NOT_SUPPORTED, ae_xattr_kind_text(AETHER_FS_KIND_NOT_SUPPORTED));
}
_tuple_int_int_string fs_removexattr_raw(const char* path, const char* name) {
    (void)path; (void)name;
    return aether_fs_iks_err(AETHER_FS_KIND_NOT_SUPPORTED, ae_xattr_kind_text(AETHER_FS_KIND_NOT_SUPPORTED));
}
_ae_xattr_pks fs_listxattr_raw(const char* path) {
    (void)path;
    return ae_xattr_pks_err(AETHER_FS_KIND_NOT_SUPPORTED, ae_xattr_kind_text(AETHER_FS_KIND_NOT_SUPPORTED));
}
#endif


#endif // AETHER_HAS_FILESYSTEM
