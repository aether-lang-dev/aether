/* ae_version.c — the version manager and the macOS Gatekeeper helper
 * (#1221 split). List/install/switch releases moved verbatim out of ae.c;
 * macos_prepare_binary travels with them (install re-signs a downloaded
 * binary) but is also called from ae.c's build path, so it is declared in
 * ae_internal.h. The download/extract helpers stay static to this file.
 */

#include "ae_internal.h"
#include "ae_sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* the doctor: varargs for its report lines, stat/dirent to inspect an
 * install tree, unistd for getpid on the compile probe */
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>     // report_newer_release: 24h cache gate
#include <dirent.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#if defined(__linux__)
/* FIEMAP: tells us whether two files already share physical extents, so a
 * repeated dedupe does not re-link (and re-report) what it already shared */
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
#endif
#ifdef _WIN32
/* MinGW has neither lstat nor S_ISLNK. stat() is the right substitute here:
 * Windows symlinks need a privilege to create and do not appear in a release
 * tarball, and the two callers only use it to skip symlinks and to read a
 * size -- both of which stat() answers correctly for every file we will
 * actually meet. Without this the Windows leg fails on -Werror rather than
 * merely warning. */
#  define lstat(p, b) stat((p), (b))
#  ifndef S_ISLNK
#    define S_ISLNK(m) (0)
#  endif
#endif
#ifdef _WIN32
#  include <windows.h>    /* GetCurrentProcessId for temp-file names */
#  include <process.h>    /* _getpid */
#  ifndef getpid
#    define getpid _getpid
#  endif
#  define EXE_EXT ".exe"
#else
#  include <unistd.h>
#  define EXE_EXT ""
#endif
#ifndef AE_VERSION
#  ifdef AETHER_VERSION
#    define AE_VERSION AETHER_VERSION
#  else
#    define AE_VERSION "dev"
#  endif
#endif

// --------------------------------------------------------------------------
// Version manager: list available releases, install, and switch versions
// --------------------------------------------------------------------------

// The release archive this host takes: aether-<ver>-<platform><ext>, with
// <platform> from ae_release_platform.h, the one helper that knows every
// release target (FreeBSD, musl, arm64). This file used to keep a table of
// its own that had no FreeBSD row and fell through to "linux-x86_64": on
// FreeBSD, `ae version install` / `ae upgrade` fetched the Linux binaries,
// installed them, and switching to them left no working ae. NULL (an
// unsupported host) now refuses instead of guessing.
#include "ae_release_platform.h"
#if defined(_WIN32)
#  define AE_ARCHIVE_EXT ".zip"
#else
#  define AE_ARCHIVE_EXT ".tar.gz"
#endif

static const char* ae_platform_name(void) {
    const char* t = ae_host_triple();
    return t ? t : "unsupported";
}

/* The canonical repository path. It must be the CURRENT one, not an old name
 * that still redirects: `ae upgrade` / `ae install` download release binaries
 * from here and install them, and curl/wget both follow redirects silently. A
 * stale owner/name only resolves while GitHub keeps the rename mapping and
 * nobody else claims the freed path; the moment someone does, the redirect
 * stops pointing here and the self-updater fetches its binaries from whatever
 * is at the old address. */
#define AE_GITHUB_REPO "aether-lang-dev/aether"

/* max_seconds caps the whole transfer; 0 means no cap, for release archives
 * whose size makes any fixed ceiling wrong. The connect timeout and the stall
 * detector below apply either way: without them a network that accepts the
 * connection and then drops every packet, a captive portal or a firewall that
 * blackholes, hangs the command indefinitely rather than failing. */
static int ae_download_raw(const char* url, const char* dest, int max_seconds,
                           int octet_stream, const char* token) {
    // Ensure parent directory exists (e.g. ~/.aether/ for releases.json)
    {
        char parent[1024];
        strncpy(parent, dest, sizeof(parent) - 1);
        parent[sizeof(parent) - 1] = '\0';
        char* slash = strrchr(parent, '/');
        if (!slash) slash = strrchr(parent, '\\');
        if (slash) { *slash = '\0'; mkdirs(parent); }
    }
#ifdef _WIN32
    /* The script is written, then run: it lives in ae's private temp
     * directory, where no one else can have made or changed it (#3744). */
    char ps_path[1024];
    if (!ae_private_temp_path(ps_path, sizeof(ps_path), "download.ps1")) return 1;
    FILE* ps = fopen(ps_path, "w");
    if (!ps) return 1;
    char ps_timeout[48] = "";
    char ps_hdrs[1100];
    snprintf(ps_hdrs, sizeof(ps_hdrs), "@{'User-Agent'='ae-cli'%s%s%s%s}",
             octet_stream ? ";'Accept'='application/octet-stream'" : "",
             token ? ";'Authorization'='Bearer " : "", token ? token : "",
             token ? "'" : "");
    if (max_seconds > 0)
        snprintf(ps_timeout, sizeof(ps_timeout), " -TimeoutSec %d", max_seconds);
    /* #2530: Stop makes a failed request (a 404 included) end the script
     * with exit code 1. Under the default preference powershell exited 0
     * having written nothing, and the caller reported a download that was
     * never made as "Downloaded file not found". */
    fprintf(ps,
        "$ProgressPreference='SilentlyContinue'\n"
        "$ErrorActionPreference='Stop'\n"
        "Invoke-WebRequest -Uri '%s' -OutFile '%s' "
        "-Headers %s%s\n",
        url, dest, ps_hdrs, ps_timeout);
    fclose(ps);
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
        "powershell -NoProfile -ExecutionPolicy Bypass -File \"%s\" >nul 2>&1", ps_path);
    int r = system(cmd);
    remove(ps_path);
    return r;
#else
    char cap[32] = "";
    char hdr[256] = "";
    char cmd[2048];
    /* The token rides in the environment and is expanded by the shell, so it
     * never appears in the command line (ps) and needs no quoting. curl and
     * wget both drop Authorization on the cross-host redirect to the CDN. */
    if (token) setenv("AE_DL_AUTH", token, 1);
    if (system("curl --version >/dev/null 2>&1") == 0) {
        if (max_seconds > 0) snprintf(cap, sizeof(cap), " --max-time %d", max_seconds);
        snprintf(hdr, sizeof(hdr), "%s%s",
                 octet_stream ? " -H 'Accept: application/octet-stream'" : "",
                 token ? " -H \"Authorization: Bearer $AE_DL_AUTH\"" : "");
        snprintf(cmd, sizeof(cmd),
                 "curl -fsSL --connect-timeout 5 --speed-limit 1024 --speed-time 20%s%s"
                 " -o \"%s\" \"%s\" 2>/dev/null", cap, hdr, dest, url);
    } else {
        if (max_seconds > 0) snprintf(cap, sizeof(cap), " --read-timeout=%d", max_seconds);
        snprintf(hdr, sizeof(hdr), "%s%s",
                 octet_stream ? " --header='Accept: application/octet-stream'" : "",
                 token ? " --header=\"Authorization: Bearer $AE_DL_AUTH\"" : "");
        snprintf(cmd, sizeof(cmd),
                 "wget -q --no-verbose --timeout=5 --tries=2%s%s"
                 " -O \"%s\" \"%s\" 2>/dev/null", cap, hdr, dest, url);
    }
    int rc = system(cmd);
    if (token) unsetenv("AE_DL_AUTH");
    return rc;
#endif
}

int ae_download(const char* url, const char* dest) {
    return ae_download_ex(url, dest, 0);
}


/* ---- GitHub release downloads: web endpoint first, REST API second --------
 *
 * https://github.com/<owner>/<repo>/releases/download/<tag>/<asset> is served
 * by a different backend from the REST API, and it can fail while the API is
 * fine (a repo-specific HTTP 504 on it was seen on 2026-11-09). The same bytes
 * come from the API: look the asset up in /releases/tags/<tag>, then fetch
 * /releases/assets/<id> with Accept: application/octet-stream, which redirects
 * to the CDN. Unauthenticated use is allowed (60 requests an hour); GITHUB_TOKEN
 * or GH_TOKEN, when set, is sent as a Bearer token to raise that. The API lists
 * a sha256 `digest` for each asset, which every release archive is checked
 * against before it is unpacked, however it was fetched (#3748).
 *
 * AE_GITHUB_WEB_BASE and AE_GITHUB_API_BASE move the two endpoints, which is
 * how the tests force the first to fail and the second to be a local server.
 * The release list (latest release, `ae version list`) is read from the API
 * endpoint too, so a test can serve it as well. */

static const char* gh_web_base(void) {
    const char* e = getenv("AE_GITHUB_WEB_BASE");
    return (e && *e) ? e : "https://github.com";
}
static const char* gh_api_base(void) {
    const char* e = getenv("AE_GITHUB_API_BASE");
    return (e && *e) ? e : "https://api.github.com";
}

/* A token worth sending: only characters a GitHub token can contain, so it is
 * safe in a header and in the PowerShell script. */
static const char* gh_token(void) {
    const char* t = getenv("GITHUB_TOKEN");
    if (!t || !*t) t = getenv("GH_TOKEN");
    if (!t || !*t || strlen(t) > 255) return NULL;
    for (const char* c = t; *c; c++)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
              (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.'))
            return NULL;
    return t;
}

static int gh_name_ok(const char* s) {
    if (!*s) return 0;
    for (; *s; s++)
        if (!((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') ||
              (*s >= '0' && *s <= '9') || *s == '_' || *s == '-' || *s == '.' || *s == '+'))
            return 0;
    return 1;
}

/* Split <web-base>/<owner>/<repo>/releases/download/<tag>/<file>. */
static int gh_parse_release_url(const char* url, char* owner, char* repo,
                                char* tag, char* file, size_t sz) {
    const char* base = gh_web_base();
    size_t bl = strlen(base);
    if (strncmp(url, base, bl) != 0 || url[bl] != '/') return 0;
    char parts[5][256];
    const char* p = url + bl + 1;
    for (int i = 0; i < 6; i++) {
        const char* slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (i == 2 || i == 3) {
            /* the literal "releases" "download" segments */
            if (n != 8 || strncmp(p, i == 2 ? "releases" : "download", 8) != 0) return 0;
        } else {
            int k = i < 2 ? i : i - 2;   /* 0 owner 1 repo 2 tag 3 file */
            if (n == 0 || n >= sizeof(parts[0])) return 0;
            memcpy(parts[k], p, n); parts[k][n] = '\0';
            if (!gh_name_ok(parts[k])) return 0;
        }
        if (i < 5) { if (!slash) return 0; p = slash + 1; }
        else if (slash) return 0;
    }
    snprintf(owner, sz, "%s", parts[0]); snprintf(repo, sz, "%s", parts[1]);
    snprintf(tag, sz, "%s", parts[2]);   snprintf(file, sz, "%s", parts[3]);
    return 1;
}

/* Find the asset called `file` in a release's JSON: its id (digits) and its
 * digest hex, when it has one. The asset object is url, id, node_id, name, ...
 * digest, so the nearest "id" before the name is the asset's own. */
static int gh_find_asset(const char* json, const char* file,
                         char* id, size_t idsz, char* digest, size_t dsz) {
    char needle[512];
    snprintf(needle, sizeof(needle), "\"%s\"", file);
    const char* p = json;
    while ((p = strstr(p, needle)) != NULL) {
        /* must be the value of a "name" key */
        const char* k = p;
        while (k > json && (k[-1] == ' ' || k[-1] == '\n' || k[-1] == '\t' || k[-1] == '\r')) k--;
        if (k > json && k[-1] == ':') {
            k--;
            while (k > json && (k[-1] == ' ' || k[-1] == '\n' || k[-1] == '\t' || k[-1] == '\r')) k--;
            if (k - json >= 6 && strncmp(k - 6, "\"name\"", 6) == 0) break;
        }
        p += strlen(needle);
    }
    if (!p) return 0;
    const char* q = p;
    const char* idp = NULL;
    while (q > json) {
        q--;
        if (strncmp(q, "\"id\"", 4) == 0) { idp = q + 4; break; }
    }
    if (!idp) return 0;
    while (*idp == ' ' || *idp == ':' || *idp == '\n' || *idp == '\t' || *idp == '\r') idp++;
    size_t n = 0;
    while (idp[n] >= '0' && idp[n] <= '9' && n + 1 < idsz) { id[n] = idp[n]; n++; }
    id[n] = '\0';
    if (n == 0) return 0;
    digest[0] = '\0';
    const char* after = p + strlen(needle);
    const char* nextname = strstr(after, "\"name\"");
    const char* d = strstr(after, "\"digest\"");
    if (d && (!nextname || d < nextname)) {
        d = strstr(d, "sha256:");
        if (d) {
            d += 7;
            size_t m = 0;
            while (((d[m] >= '0' && d[m] <= '9') || (d[m] >= 'a' && d[m] <= 'f')) && m + 1 < dsz) {
                digest[m] = d[m]; m++;
            }
            digest[m] = '\0';
            if (m != 64) digest[0] = '\0';
        }
    }
    return 1;
}

/* The `tag` release's API listing of `slug` ("owner/repo"), as a string the
 * caller frees, or NULL with a one-line reason left in why. */
static char* gh_release_json(const char* slug, const char* tag, char* why, size_t whysz) {
    char json_path[1024], url[768];
    /* Read back below: in ae's private temp directory, not at a name in the
     * shared one that another user could make first (#3744). */
    if (!ae_private_temp_path(json_path, sizeof(json_path), "release-asset.json")) {
        snprintf(why, whysz, "no private temp directory for the API's reply");
        return NULL;
    }
    snprintf(url, sizeof(url), "%s/repos/%s/releases/tags/%s", gh_api_base(), slug, tag);
    if (ae_download_raw(url, json_path, 30, 0, gh_token()) != 0) {
        remove(json_path);
        snprintf(why, whysz, "the API could not be read for %s (no network, no such release, or its rate limit)", tag);
        return NULL;
    }
    char* json = NULL;
    FILE* f = fopen(json_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        json = n > 0 ? (char*)malloc((size_t)n + 1) : NULL;
        if (json) { size_t got = fread(json, 1, (size_t)n, f); json[got] = '\0'; }
        fclose(f);
    }
    remove(json_path);
    if (!json) snprintf(why, whysz, "the API's listing of %s could not be read back", tag);
    return json;
}

/* Look the asset `file` up in the `tag` release's API listing of `slug`
 * ("owner/repo"): its id and its sha256 digest ("" when none is listed).
 * 0 on success; otherwise a one-line reason is left in why. */
static int gh_release_asset_info(const char* slug, const char* tag, const char* file,
                                 char* id, size_t idsz, char* digest, size_t dsz,
                                 char* why, size_t whysz) {
    char* json = gh_release_json(slug, tag, why, whysz);
    if (!json) return 1;
    int found = gh_find_asset(json, file, id, idsz, digest, dsz);
    free(json);
    if (!found) {
        snprintf(why, whysz, "the %s release lists no asset called %s", tag, file);
        return 1;
    }
    return 0;
}

/* Fetch the release asset through the REST API. 0 on success; on failure a
 * one-line reason is left in why. */
static int gh_download_via_api(const char* owner, const char* repo, const char* tag,
                               const char* file, const char* dest,
                               char* why, size_t whysz) {
    char slug[520], id[32], digest[72], url[768];
    snprintf(slug, sizeof(slug), "%s/%s", owner, repo);
    if (gh_release_asset_info(slug, tag, file, id, sizeof(id), digest, sizeof(digest), why, whysz) != 0)
        return 1;
    snprintf(url, sizeof(url), "%s/repos/%s/releases/assets/%s", gh_api_base(), slug, id);
    if (ae_download_raw(url, dest, 0, 1, gh_token()) != 0) {
        remove(dest);
        snprintf(why, whysz, "the API asset download failed");
        return 1;
    }
    if (digest[0]) {
        char got[65];
        if (ae_sha256_file_hex(dest, got) != 0 || strcmp(got, digest) != 0) {
            remove(dest);
            snprintf(why, whysz, "the API download does not match the sha256 digest GitHub lists for %s", file);
            return 1;
        }
    }
    return 0;
}

/* ---- Release verification: SHA256SUMS, its signature, build provenance ----
 *
 * Every release since #3752 carries SHA256SUMS (the sha256 of each of its
 * assets, as sha256sum writes them), SHA256SUMS.sigstore.json (a keyless
 * cosign signature of that file, made by the release workflow with its
 * GitHub OIDC identity and logged in Rekor) and a build provenance
 * attestation for each asset (actions/attest-build-provenance). An archive
 * is installed only when:
 *
 *   - its line in SHA256SUMS matches it, and so does the digest the API
 *     lists, when the API could be read;
 *   - with cosign on PATH, the signature verifies as made by the release
 *     workflow of AE_GITHUB_REPO, under GitHub's token issuer;
 *   - with gh on PATH and logged in, `gh attestation verify` accepts the
 *     archive as built by that workflow.
 *
 * What could not be checked is said, never passed over: no cosign, or no
 * gh, is a line on the output, not a refusal. A release older than
 * AE_SIGNED_SINCE has neither file; its archive is checked against the API's
 * digest, as #3748 did, so every older version still installs. One at or
 * above it without SHA256SUMS is refused. */

#define AE_SUMS_NAME "SHA256SUMS"
#define AE_SIG_NAME  "SHA256SUMS.sigstore.json"

/* The signing floor: the first release signed. A release at or above it must
 * have SHA256SUMS, and its bundle when cosign is installed; one without them
 * is refused, so someone who can edit a release cannot delete them and have
 * its archive taken on GitHub's digest alone. It must be the first release
 * published by a release.yml that has the sign job: release.yml's publish
 * job fails a release that disagrees with it. Equal to SIGNED_SINCE in
 * get.sh and signed_since in scripts/verify-release-asset.sh
 * (tests/scripts/check_signing_floor.sh, in make check-tests). */
#define AE_SIGNED_SINCE "0.927.0"

/* The first three numbers of a version ("v" optional, anything after the
 * third ignored) into v[3]. 0 when it does not start X.Y.Z. */
static int version_triple(const char* s, unsigned long v[3]) {
    if (*s == 'v') s++;
    for (int i = 0; i < 3; i++) {
        if (*s < '0' || *s > '9') return 0;
        char* end;
        v[i] = strtoul(s, &end, 10);
        s = end;
        if (i < 2) {
            if (*s != '.') return 0;
            s++;
        }
    }
    return 1;
}

/* 1 when `tag` is at or above AE_SIGNED_SINCE, or is not a version at all;
 * 0 when it is older. */
static int release_is_signed(const char* tag) {
    unsigned long t[3], f[3];
    if (!version_triple(tag, t) || !version_triple(AE_SIGNED_SINCE, f)) return 1;
    for (int i = 0; i < 3; i++)
        if (t[i] != f[i]) return t[i] > f[i];
    return 1;
}

/* Fetch the release file `name` to `dest`: the release URL, then, when the
 * listing gave its id, the API. 0 when fetched. */
static int gh_fetch_release_file(const char* slug, const char* tag, const char* name,
                                 const char* json, const char* dest) {
    char url[1024];
    snprintf(url, sizeof(url), "%s/%s/releases/download/%s/%s", gh_web_base(), slug, tag, name);
    if (ae_download_raw(url, dest, 60, 0, NULL) == 0) return 0;
    remove(dest);
    char id[32], digest[72];
    if (!json || !gh_find_asset(json, name, id, sizeof(id), digest, sizeof(digest))) return 1;
    snprintf(url, sizeof(url), "%s/repos/%s/releases/assets/%s", gh_api_base(), slug, id);
    if (ae_download_raw(url, dest, 60, 1, gh_token()) != 0) {
        remove(dest);
        return 1;
    }
    return 0;
}

/* The sha256 the SHA256SUMS at `sums_path` gives `file`, into hex[65]. 1 when
 * it names the file once, in a line as sha256sum writes one; 0 when it does
 * not name it; -1 when it names it more than once, or in a malformed line. */
static int sums_lookup(const char* sums_path, const char* file, char hex[65]) {
    FILE* f = fopen(sums_path, "rb");
    if (!f) return 0;
    char line[1024];
    int found = 0;
    size_t flen = strlen(file);
    while (fgets(line, sizeof(line), f)) {
        size_t n = strcspn(line, "\r\n");
        line[n] = '\0';
        /* "<64 hex digits><space><space, or * for binary mode><name>" */
        if (n != 66 + flen || strcmp(line + 66, file) != 0) continue;
        int ok = line[64] == ' ' && (line[65] == ' ' || line[65] == '*');
        for (int i = 0; i < 64 && ok; i++)
            ok = (line[i] >= '0' && line[i] <= '9') || (line[i] >= 'a' && line[i] <= 'f');
        if (!ok || found) { fclose(f); return -1; }
        memcpy(hex, line, 64);
        hex[64] = '\0';
        found = 1;
    }
    fclose(f);
    return found;
}

/* `text` with each character an extended regular expression reads as syntax
 * escaped, into out[outsz]. 0 when it does not fit. */
static int regex_literal(const char* text, char* out, size_t outsz) {
    size_t w = 0;
    for (const char* p = text; *p; p++) {
        if (strchr("\\.*^$+?(){}|[]", *p)) {
            if (w + 1 >= outsz) return 0;
            out[w++] = '\\';
        }
        if (w + 1 >= outsz) return 0;
        out[w++] = *p;
    }
    out[w] = '\0';
    return 1;
}

/* The identity, as an anchored pattern, that the signature of SHA256SUMS
 * and each asset's provenance must carry: this repository's release
 * workflow, run from main (a release the tag job made) or from `tag` (a tag
 * pushed by hand), and no other ref. The same as get.sh's. 0 when it does
 * not fit. */
static int release_identity_regex(const char* tag, char* out, size_t outsz) {
    char repo[160], rtag[160];
    if (!regex_literal(AE_GITHUB_REPO, repo, sizeof(repo)) || !regex_literal(tag, rtag, sizeof(rtag)))
        return 0;
    int n = snprintf(out, outsz,
                     "^https://github\\.com/%s/\\.github/workflows/release\\.yml@refs/(heads/main|tags/%s)$",
                     repo, rtag);
    return n > 0 && (size_t)n < outsz;
}

/* Run `cmd` with its output hidden: 1 when it exited 0. */
static int verify_tool_ok(const char* cmd) {
    return run_cmd_quiet(cmd) == 0;
}

/* Verify the keyless signature of SHA256SUMS with cosign: the certificate
 * must carry the release identity (release_identity_regex) under GitHub's
 * token issuer. 1 verified, 0 refused. cosign 3 writes the sigstore bundle
 * format, which cosign 2 reads only with --new-bundle-format, so a refusal
 * is asked again with it. */
static int cosign_verifies(const char* cosign, const char* tag, const char* sums,
                           const char* sig) {
    char idre[512];
    if (!release_identity_regex(tag, idre, sizeof(idre))) return 0;
    for (int fmt = 0; fmt < 2; fmt++) {
        char cmd[4096];
        snprintf(cmd, sizeof(cmd),
                 "\"%s\" verify-blob%s --bundle \"%s\" --certificate-identity-regexp %s"
                 " --certificate-oidc-issuer https://token.actions.githubusercontent.com \"%s\"",
                 cosign, fmt ? " --new-bundle-format" : "", sig, idre, sums);
        if (verify_tool_ok(cmd)) return 1;
    }
    return 0;
}

/* Is the file at `path` the release asset `file` of `tag`? See above. 0 when
 * it is, with what was checked and what was not printed; otherwise why says
 * why not, and nothing in it may be unpacked. */
static int gh_verify_release_asset(const char* slug, const char* tag, const char* file,
                                   const char* path, char* why, size_t whysz) {
    char reason[256] = "";
    char* json = gh_release_json(slug, tag, reason, sizeof(reason));
    char id[32], digest[72] = "";
    int listed = json && gh_find_asset(json, file, id, sizeof(id), digest, sizeof(digest));
    char sid[32], sdig[72];
    int sums_listed = json && gh_find_asset(json, AE_SUMS_NAME, sid, sizeof(sid), sdig, sizeof(sdig));
    if (json && !listed) {
        digest[0] = '\0';
        snprintf(reason, sizeof(reason), "the %s release lists no asset called %s", tag, file);
    }

    char got[65];
    if (ae_sha256_file_hex(path, got) != 0) {
        free(json);
        snprintf(why, whysz, "%s cannot be verified: the download could not be read back.", file);
        return 1;
    }

    /* SHA256SUMS, when the release has one. Without the listing it is still
     * tried at the release URL: a release that has it is checked by it. */
    char sums_path[1024];
    if (!ae_private_temp_path(sums_path, sizeof(sums_path), AE_SUMS_NAME)) {
        free(json);
        snprintf(why, whysz, "%s cannot be verified: no private temp directory.", file);
        return 1;
    }
    int have_sums = 0;
    if (sums_listed || !json) {
        have_sums = gh_fetch_release_file(slug, tag, AE_SUMS_NAME, json, sums_path) == 0;
        if (!have_sums && sums_listed) {
            free(json);
            snprintf(why, whysz, "%s cannot be verified: the %s release lists %s, and it could not "
                                 "be fetched. Nothing was installed. Try again later.",
                     file, tag, AE_SUMS_NAME);
            return 1;
        }
    }

    if (!have_sums) {
        free(json);
        /* A signed release without SHA256SUMS: someone took it away, and the
         * digest the same person can rewrite is no check at all. */
        if (release_is_signed(tag)) {
            snprintf(why, whysz, "%s cannot be verified: %s is at or above %s, the first signed "
                                 "release, and its %s is missing. Nothing was installed.",
                     file, tag, AE_SIGNED_SINCE, AE_SUMS_NAME);
            return 1;
        }
        /* A release from before #3752: GitHub's digest is all there is. */
        if (reason[0]) {
            snprintf(why, whysz,
                     "%s cannot be verified: %s, so its sha256 digest is unknown. Nothing was "
                     "installed. Try again later, or set GITHUB_TOKEN to raise the API's rate limit.",
                     file, reason);
            return 1;
        }
        if (!digest[0]) {
            snprintf(why, whysz, "%s cannot be verified: the %s release lists no sha256 digest for it. "
                                 "Nothing was installed.", file, tag);
            return 1;
        }
        if (strcmp(got, digest) != 0) {
            snprintf(why, whysz, "%s does not match the sha256 digest GitHub lists for it (expected %s, "
                                 "got %s). Nothing was installed.", file, digest, got);
            return 1;
        }
        printf("Verified %s against its sha256 digest.\n", file);
        printf("  %s predates signed checksums (%s): it has no signature or build provenance "
               "to check.\n", tag, AE_SUMS_NAME);
        return 0;
    }

    char want[65];
    int s = sums_lookup(sums_path, file, want);
    if (s != 1 || strcmp(got, want) != 0 || (digest[0] && strcmp(got, digest) != 0)) {
        remove(sums_path);
        free(json);
        if (s != 1)
            snprintf(why, whysz, "%s cannot be verified: %s %s. Nothing was installed.", file,
                     AE_SUMS_NAME, s == 0 ? "does not list it"
                                          : "lists it twice, or in a line sha256sum would not write");
        else if (strcmp(got, want) != 0)
            snprintf(why, whysz, "%s does not match its sha256 in %s (expected %s, got %s). Nothing "
                                 "was installed.", file, AE_SUMS_NAME, want, got);
        else
            snprintf(why, whysz, "%s does not match the sha256 digest GitHub lists for it (expected %s, "
                                 "got %s). Nothing was installed.", file, digest, got);
        return 1;
    }
    printf("Verified %s against %s%s.\n", file, AE_SUMS_NAME,
           digest[0] ? " and the sha256 digest GitHub lists" : "");

    /* The signature of SHA256SUMS, with cosign. */
    char* cosign = ae_resolve_program("cosign");
    if (cosign) {
        char sig_path[1024];
        int have_sig = ae_private_temp_path(sig_path, sizeof(sig_path), AE_SIG_NAME) &&
                       gh_fetch_release_file(slug, tag, AE_SIG_NAME, json, sig_path) == 0;
        int ok = have_sig && cosign_verifies(cosign, tag, sums_path, sig_path);
        if (have_sig) remove(sig_path);
        free(cosign);
        if (!ok) {
            remove(sums_path);
            free(json);
            if (!have_sig)
                snprintf(why, whysz, "%s cannot be verified: %s could not be fetched for cosign. "
                                     "Nothing was installed.", file, AE_SIG_NAME);
            else
                snprintf(why, whysz, "the signature of %s for %s does not verify with cosign as "
                                     "made by %s's release workflow. Nothing was installed.",
                         AE_SUMS_NAME, tag, AE_GITHUB_REPO);
            return 1;
        }
        printf("  The signature of %s verified with cosign (%s's release workflow).\n",
               AE_SUMS_NAME, AE_GITHUB_REPO);
    } else {
        printf("  The signature of %s was not checked: cosign is not installed.\n", AE_SUMS_NAME);
    }
    remove(sums_path);
    free(json);

    /* The archive's build provenance, with gh. */
    char* gh = ae_resolve_program("gh");
    int gh_ready = 0;
    if (gh) {
        char cmd[2048];
        snprintf(cmd, sizeof(cmd), "\"%s\" auth status", gh);
        gh_ready = verify_tool_ok(cmd);
    }
    if (gh_ready) {
        /* The identity the signature carries, anchored: --signer-workflow
         * matches a prefix, and so takes the release workflow run from any
         * branch or tag. */
        char idre[512];
        char cmd[4096];
        int ok = release_identity_regex(tag, idre, sizeof(idre));
        if (ok) {
            snprintf(cmd, sizeof(cmd),
                     "\"%s\" attestation verify \"%s\" --repo %s --cert-identity-regex %s"
                     " --cert-oidc-issuer https://token.actions.githubusercontent.com",
                     gh, path, AE_GITHUB_REPO, idre);
            ok = verify_tool_ok(cmd);
        }
        free(gh);
        if (!ok) {
            snprintf(why, whysz, "%s has no build provenance from %s's release workflow that "
                                 "`gh attestation verify` accepts. Nothing was installed.",
                     file, AE_GITHUB_REPO);
            return 1;
        }
        printf("  Its build provenance verified with gh attestation verify.\n");
    } else {
        printf("  Its build provenance was not checked: gh is %s.\n",
               gh ? "not logged in" : "not installed");
        free(gh);
    }
    return 0;
}

// Download url → dest file. Uses curl/wget on POSIX, PowerShell on Windows.
// Creates parent directories of dest if they don't exist.
/* A GitHub release-asset URL that fails is retried through the REST API (see
 * above); every other URL is a plain download. */
int ae_download_ex(const char* url, const char* dest, int max_seconds) {
    if (ae_download_raw(url, dest, max_seconds, 0, NULL) == 0) return 0;
    char owner[256], repo[256], tag[256], file[256];
    if (!gh_parse_release_url(url, owner, repo, tag, file, 256)) return 1;
    remove(dest);
    char why[256];
    fprintf(stderr, "ae: %s failed; retrying through the GitHub API\n", url);
    if (gh_download_via_api(owner, repo, tag, file, dest, why, sizeof(why)) == 0) return 0;
    fprintf(stderr, "ae: both ways of fetching %s failed: the release URL, and the GitHub API (%s).\n",
            file, why);
    return 1;
}

/* Extract archive -> dest_dir: a .zip on Windows; a .tar.gz, or a .tar.xz
 * (Zig's archives, for `ae toolchain zig`), elsewhere. */
int ae_extract(const char* archive, const char* dest_dir) {
#ifdef _WIN32
    char ps_path[1024];
    if (!ae_private_temp_path(ps_path, sizeof(ps_path), "extract.ps1")) return 1;   /* #3744 */
    FILE* ps = fopen(ps_path, "w");
    if (!ps) return 1;
    /* Stop, as in ae_download_raw (#2530): an archive Expand-Archive could
     * not read must end the script with exit code 1, not 0. */
    fprintf(ps,
        "$ProgressPreference='SilentlyContinue'\n"
        "$ErrorActionPreference='Stop'\n"
        "Expand-Archive -Path '%s' -DestinationPath '%s' -Force\n",
        archive, dest_dir);
    fclose(ps);
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
        "powershell -NoProfile -ExecutionPolicy Bypass -File \"%s\" >nul 2>&1", ps_path);
    int r = system(cmd);
    remove(ps_path);
    return r;
#else
    size_t n = strlen(archive);
    const char* mode = (n > 7 && strcmp(archive + n - 7, ".tar.xz") == 0) ? "-xJf" : "-xzf";
    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "tar %s \"%s\" -C \"%s\"", mode, archive, dest_dir);
    return system(cmd);
#endif
}

// Clear macOS Gatekeeper state on a freshly installed/copied binary.
//
// Released Aether binaries are adhoc-signed and get a quarantine xattr
// the moment they're downloaded. Clearing the quarantine alone is not
// enough: Gatekeeper also caches an "assessment" per file, and an
// ad-hoc-signed binary from an untrusted source is rejected by default.
// The rejection manifests as the shell seeing "Killed: 9" (SIGKILL) or
// `ae` hanging for seconds while `syspolicyd` evaluates the binary.
//
// The reliable fix is to re-sign in place with `codesign --force --sign -`.
// This refreshes the CDHash and creates a local ad-hoc signature that
// Gatekeeper allows to execute without notarization checks. Combined with
// clearing the quarantine attribute, the binary runs cleanly right away.
//
// No-op on Linux and Windows, which have no Gatekeeper equivalent.
void macos_prepare_binary(const char* path) {
#ifdef __APPLE__
    if (!path || !*path) return;
    char cmd[2048];
    // Re-sign in place. Suppress both success and failure output so a
    // missing codesign (unusual but not impossible on stripped systems)
    // degrades to quarantine-clear only.
    snprintf(cmd, sizeof(cmd),
             "codesign --force --sign - \"%s\" >/dev/null 2>&1", path);
    (void)system(cmd);
    // Clear quarantine + any other resource forks/xattrs that would
    // otherwise trigger an extra syspolicyd round-trip on first run.
    snprintf(cmd, sizeof(cmd), "xattr -cr \"%s\" >/dev/null 2>&1", path);
    (void)system(cmd);
#else
    (void)path;
#endif
}

// Prepare every executable in a bin directory. Used after install/extract
// and after copying binaries into ~/.aether/bin/ from a versioned install.
static void macos_prepare_bin_dir(const char* bin_dir) {
#ifdef __APPLE__
    if (!bin_dir || !*bin_dir) return;
    char cmd[2048];
    // find + xargs handles spaces via -print0/-0. We only touch regular
    // files; symlinks are skipped so we don't re-sign a link's target.
    snprintf(cmd, sizeof(cmd),
             "find \"%s\" -maxdepth 1 -type f -perm +111 -print0 2>/dev/null "
             "| xargs -0 -I {} codesign --force --sign - \"{}\" >/dev/null 2>&1",
             bin_dir);
    (void)system(cmd);
    snprintf(cmd, sizeof(cmd), "xattr -cr \"%s\" >/dev/null 2>&1", bin_dir);
    (void)system(cmd);
#else
    (void)bin_dir;
#endif
}

// List available releases from GitHub. Marks installed + current versions.
static int cmd_version_list(void) {
    const char* home = get_home_dir();

    // Determine which version is actually active.
    // Priority: 1) ~/.aether/active_version file (authoritative — written by install.sh and ae version use)
    //           2) ~/.aether/current symlink (legacy fallback)
    //           3) compiled-in AE_VERSION (fallback)
    char active_ver[64] = "";

    // Check active_version file first (always authoritative)
    {
        char avpath[512];
#ifdef _WIN32
        snprintf(avpath, sizeof(avpath), "%s\\.aether\\active_version", home);
#else
        snprintf(avpath, sizeof(avpath), "%s/.aether/active_version", home);
#endif
        FILE* avf = fopen(avpath, "r");
        if (avf) {
            if (fgets(active_ver, sizeof(active_ver), avf)) {
                char* nl = strchr(active_ver, '\n'); if (nl) *nl = '\0';
                char* cr = strchr(active_ver, '\r'); if (cr) *cr = '\0';
            }
            fclose(avf);
        }
    }

#ifndef _WIN32
    // Legacy fallback: resolve ~/.aether/current symlink
    if (active_ver[0] == '\0') {
        char current_link[512], target[1024];
        snprintf(current_link, sizeof(current_link), "%s/.aether/current", home);
        ssize_t rlen = readlink(current_link, target, sizeof(target) - 1);
        if (rlen > 0) {
            target[rlen] = '\0';
            const char* last = strrchr(target, '/');
            if (last) last++; else last = target;
            if (last[0] == 'v') last++;
            strncpy(active_ver, last, sizeof(active_ver) - 1);
            active_ver[sizeof(active_ver) - 1] = '\0';
        }
    }
#endif

    // Fallback: use compiled-in version
    if (active_ver[0] == '\0') {
        strncpy(active_ver, AE_VERSION, sizeof(active_ver) - 1);
        active_ver[sizeof(active_ver) - 1] = '\0';
    }

    // Fetch the GitHub releases JSON into a temp file
    char json_path[1024];
    if (!ae_private_temp_path(json_path, sizeof(json_path), "releases.json")) return 1;   /* #3744 */
    char url[768];
    snprintf(url, sizeof(url), "%s/repos/" AE_GITHUB_REPO "/releases?per_page=20", gh_api_base());

    printf("Fetching release list...\n");
    if (ae_download(url, json_path) != 0) {
        fprintf(stderr, "Failed to fetch releases. Check your internet connection.\n");
        return 1;
    }

    FILE* f = fopen(json_path, "r");
    if (!f) {
        fprintf(stderr, "Failed to read release data.\n");
        return 1;
    }

    printf("\nAvailable Aether releases  (platform: %s):\n\n", ae_platform_name());
    printf("  %-16s  %s\n", "Version", "Status");
    printf("  %-16s  %s\n", "-------", "------");

    // Read whole file, scan for "tag_name" occurrences
    char buf[131072];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    remove(json_path);
    buf[n] = '\0';

    int found = 0;
    char* p = buf;
    while ((p = strstr(p, "\"tag_name\"")) != NULL) {
        p += 10;  // skip past "tag_name"
        char* q = strchr(p, '"'); if (!q) break; q++;   // opening "
        char* end = strchr(q, '"'); if (!end) break;
        size_t len = (size_t)(end - q);
        if (len == 0 || len > 32) { p = end + 1; continue; }

        char tag[33];
        memcpy(tag, q, len);
        tag[len] = '\0';
        p = end + 1;
        /* A tag that is not a version is not offered for install (#3744). */
        if (!ae_version_ok(tag)) continue;

        // v-prefix normalisation: strip 'v' to compare with active version
        const char* ver = (tag[0] == 'v') ? tag + 1 : tag;
        bool is_current = strcmp(ver, active_ver) == 0;

        // Check locally installed
        char ver_dir[512];
        snprintf(ver_dir, sizeof(ver_dir), "%s/.aether/versions/%s", home, tag);
        bool installed = dir_exists(ver_dir);

        const char* status = is_current ? "* current"
                           : installed  ? "  installed"
                                        : "";
        printf("  %-16s  %s\n", tag, status);
        found++;
    }

    if (!found) {
        printf("  (no releases found)\n");
    }
    printf("\n");
    // Show latest found tag in examples (or fallback)
    if (found > 0) {
        // First tag found is the latest (GitHub returns newest first)
        // Re-scan to get it
        char latest[33] = "v0.1.0";
        char* lp = strstr(buf, "\"tag_name\"");
        if (lp) {
            lp += 10;
            char* lq = strchr(lp, '"'); if (lq) { lq++;
            char* le = strchr(lq, '"'); if (le) {
                size_t ll = (size_t)(le - lq);
                if (ll > 0 && ll < sizeof(latest)) { memcpy(latest, lq, ll); latest[ll] = '\0'; }
            }}
        }
        printf("Install a version:  ae version install %s\n", latest);
        printf("Switch versions:    ae version use %s\n", latest);
    } else {
        printf("Install a version:  ae version install <version>\n");
        printf("Switch versions:    ae version use <version>\n");
    }
    return 0;
}

// Download and install a specific version into ~/.aether/versions/<tag>/
static int fetch_latest_release_tag(char* out, size_t outlen);

/* #2530: the archive for `vtag` could not be had. Ask GitHub why, so the
 * reader knows whether to wait, pick another version or look at the
 * network: the tag may have no release published yet (a release follows its
 * tag once that tag's build has finished), or the release may carry no
 * archive for this platform. Asked only after a download failed, so an
 * install that works makes no API call. */
static void explain_missing_release(const char* vtag, const char* filename) {
    char json_path[1024];
    if (!ae_private_temp_path(json_path, sizeof(json_path), "release.json")) return;   /* #3744 */
    char url[768];
    snprintf(url, sizeof(url), "%s/repos/" AE_GITHUB_REPO "/releases/tags/%s", gh_api_base(), vtag);
    int has_release = ae_download_ex(url, json_path, 15) == 0;
    int has_asset = 0;
    if (has_release) {
        FILE* f = fopen(json_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            char* buf = n > 0 ? (char*)malloc((size_t)n + 1) : NULL;
            if (buf) {
                size_t got = fread(buf, 1, (size_t)n, f);
                buf[got] = '\0';
                has_asset = strstr(buf, filename) != NULL;
                free(buf);
            }
            fclose(f);
        } else {
            has_release = 0;
        }
    }
    remove(json_path);
    char latest[64];
    int known = fetch_latest_release_tag(latest, sizeof(latest)) == 0;
    if (!known) {
        fprintf(stderr, "GitHub's release list could not be read (no network, or its "
                        "API rate limit), so why the download failed is unknown.\n");
        return;
    }
    if (!has_release)
        fprintf(stderr, "%s has no published release, so there is no archive to "
                        "download yet; a release follows its tag once that tag's "
                        "build has finished.\n", vtag);
    else if (!has_asset)
        fprintf(stderr, "The %s release has no archive for %s (%s).\n",
                vtag, ae_platform_name(), filename);
    fprintf(stderr, "The latest release is %s. Available versions: ae version list\n", latest);
}

/* A version named on the command line or by GitHub: it becomes part of a
 * URL, a path and shell or PowerShell command lines, so anything but a
 * version is refused before it reaches one (#3744). */
static int version_arg_ok(const char* version) {
    if (version && ae_version_ok(version) && strlen(version) < 60) return 1;
    fprintf(stderr, "Error: '%s' is not a version: a tag name, of letters, digits, '.', '-', '_' and '+'.\n",
            version ? version : "");
    return 0;
}

/* The Homebrew formulae a binary loads by absolute path, space-separated
 * into out, once each: the load commands of a Mach-O name each library's
 * path (/opt/homebrew/opt/<formula>/lib/..., /usr/local/opt/<formula>/...
 * on Intel). Read from the file, so a Mac without Xcode's otool can say
 * which. The load commands lead the file; its first 512 KB holds them. */
static void homebrew_formulae(const char* bin, char* out, size_t outsz) {
    static const char* const prefixes[] = { "/opt/homebrew/opt/", "/usr/local/opt/" };
    if (!out || outsz == 0) return;
    out[0] = '\0';
    FILE* f = fopen(bin, "rb");
    if (!f) return;
    size_t cap = 512 * 1024;
    unsigned char* buf = malloc(cap);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        for (int p = 0; p < 2; p++) {
            size_t pl = strlen(prefixes[p]);
            if (i + pl >= n || memcmp(buf + i, prefixes[p], pl) != 0) continue;
            size_t s = i + pl, e = s;
            while (e < n && e - s < 64) {
                unsigned char c = buf[e];
                int name_char = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '@' || c == '.' ||
                                c == '_' || c == '+' || c == '-';
                if (!name_char) break;
                e++;
            }
            if (e == s || e >= n || buf[e] != '/') continue;
            size_t len = e - s;
            int seen = 0;
            const char* q = out;
            while (*q) {
                const char* sp = strchr(q, ' ');
                size_t wl = sp ? (size_t)(sp - q) : strlen(q);
                if (wl == len && memcmp(q, buf + s, len) == 0) { seen = 1; break; }
                if (!sp) break;
                q = sp + 1;
            }
            if (seen || used + len + 2 > outsz) continue;
            if (used) out[used++] = ' ';
            memcpy(out + used, buf + s, len);
            used += len;
            out[used] = '\0';
        }
    }
    free(buf);
}

/* Does the toolchain just unpacked into ver_dir start on this machine? A
 * binary that needs a library the machine lacks never reaches main: macOS's
 * dyld aborts it ("Library not loaded"), as the 0.948.0 to 0.953.0 macOS
 * releases did without Homebrew's libnghttp2, brotli, openssl@4, pcre2 and
 * zstd (#3899), and `ae upgrade` switched to them all the same. Each binary
 * is run once, with an argument that only prints. Returns 1 when both start
 * (or cannot be asked), 0 after saying why not and, when the binary loads
 * Homebrew's libraries, which formulae to install. */
static int toolchain_starts(const char* ver_dir, const char* vtag) {
    static const char* const tools[][2] = { { "ae", "help" }, { "aetherc", "--version" } };
    for (int t = 0; t < 2; t++) {
        char bin[1200];
        snprintf(bin, sizeof(bin), "%s/bin/%s" EXE_EXT, ver_dir, tools[t][0]);
        if (!path_exists(bin)) continue;
        char cmd[1400];
#ifdef _WIN32
        snprintf(cmd, sizeof(cmd), "\"%s\" %s 2>&1", bin, tools[t][1]);
        FILE* pipe = _popen(cmd, "r");
#else
        snprintf(cmd, sizeof(cmd), "'%s' %s 2>&1", bin, tools[t][1]);
        FILE* pipe = popen(cmd, "r");
#endif
        if (!pipe) continue;
        char said[1024];
        size_t n = 0;
        char chunk[512];
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), pipe)) > 0) {
            size_t take = got < sizeof(said) - 1 - n ? got : sizeof(said) - 1 - n;
            memcpy(said + n, chunk, take);
            n += take;
        }
        said[n] = '\0';
#ifdef _WIN32
        int status = _pclose(pipe);
#else
        int status = pclose(pipe);
#endif
        if (status == 0) continue;
        fprintf(stderr, "Error: Aether %s does not start on this machine: `%s %s` failed",
                vtag, tools[t][0], tools[t][1]);
        fprintf(stderr, n ? ":\n" : ".\n");
        for (const char* line = said; n && *line; ) {
            const char* nl = strchr(line, '\n');
            int len = nl ? (int)(nl - line) : (int)strlen(line);
            fprintf(stderr, "    %.*s\n", len, line);
            if (!nl) break;
            line = nl + 1;
        }
        char formulae[512];
        homebrew_formulae(bin, formulae, sizeof(formulae));
        if (formulae[0]) {
            fprintf(stderr, "It loads libraries from Homebrew. Install them, then install again:\n");
            fprintf(stderr, "    brew install %s\n", formulae);
            fprintf(stderr, "    ae version install %s\n", vtag);
        }
        fprintf(stderr, "Nothing was switched; the version in use is unchanged.\n");
        return 0;
    }
    return 1;
}

static int cmd_version_install(const char* version) {
    if (!version_arg_ok(version)) return 1;
    char vtag[64];
    if (version[0] != 'v') snprintf(vtag, sizeof(vtag), "v%s", version);
    else { strncpy(vtag, version, sizeof(vtag) - 1); vtag[sizeof(vtag)-1] = '\0'; }

    const char* ver = vtag + 1;  // strip leading 'v'
    const char* home = get_home_dir();

    char ver_dir[512];
    snprintf(ver_dir, sizeof(ver_dir), "%s/.aether/versions/%s", home, vtag);
    if (dir_exists(ver_dir)) {
        // Verify the install is complete by checking for binaries
        char probe[1024];
        int has_binary = 0;
#ifdef _WIN32
        snprintf(probe, sizeof(probe), "%s\\bin\\aetherc.exe", ver_dir);
        if (path_exists(probe)) has_binary = 1;
        snprintf(probe, sizeof(probe), "%s\\aetherc.exe", ver_dir);
        if (path_exists(probe)) has_binary = 1;
#else
        snprintf(probe, sizeof(probe), "%s/bin/aetherc", ver_dir);
        if (path_exists(probe)) has_binary = 1;
        snprintf(probe, sizeof(probe), "%s/aetherc", ver_dir);
        if (path_exists(probe)) has_binary = 1;
#endif
        if (has_binary) {
            // Also verify the install has sources or a prebuilt lib —
            // old ae versions had an extraction bug that only copied bin/
            char lib_probe[1024], share_probe[1024];
            int has_sources = 0;
            snprintf(lib_probe, sizeof(lib_probe), "%s/lib/aether/libaether.a", ver_dir);
            if (path_exists(lib_probe)) has_sources = 1;
            snprintf(share_probe, sizeof(share_probe), "%s/share/aether/runtime", ver_dir);
            if (dir_exists(share_probe)) has_sources = 1;
            if (has_sources) {
                printf("Version %s is already installed.\n", vtag);
                printf("Switch to it with: ae version use %s\n", vtag);
                return 0;
            }
            printf("Version %s has binaries but missing lib/share, reinstalling...\n", vtag);
            // Fall through to remove and re-download
        }
        // Incomplete install — remove and re-download
        printf("Incomplete installation of %s detected, reinstalling...\n", vtag);
#ifdef _WIN32
        char rm_cmd[1024];
        snprintf(rm_cmd, sizeof(rm_cmd), "rmdir /S /Q \"%s\"", ver_dir);
        if (system(rm_cmd) != 0) {
            fprintf(stderr, "Warning: failed to remove incomplete install at %s\n", ver_dir);
        }
#else
        char rm_cmd[1024];
        snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", ver_dir);
        if (system(rm_cmd) != 0) {
            fprintf(stderr, "Warning: failed to remove incomplete install at %s\n", ver_dir);
        }
#endif
    }

    // Build URL and local archive path
    const char* plat = ae_host_triple();
    if (!plat) {
        fprintf(stderr, "Error: there is no Aether release build for this host's platform,\n"
                        "so there is nothing to download. Build from source instead:\n"
                        "https://github.com/" AE_GITHUB_REPO "/blob/main/docs/bootstrap-from-source.md\n");
        return 1;
    }
    char filename[256], url[1024], archive[512];
    snprintf(filename, sizeof(filename),
        "aether-%s-%s" AE_ARCHIVE_EXT, ver, plat);
    snprintf(url, sizeof(url),
        "%s/" AE_GITHUB_REPO "/releases/download/%s/%s",
        gh_web_base(), vtag, filename);
    snprintf(archive, sizeof(archive), "%s/.aether/%s", home, filename);

    printf("Downloading Aether %s for %s...\n", vtag, plat);
    fflush(stdout);
    if (ae_download(url, archive) != 0) {
        remove(archive);
        fprintf(stderr, "Error: could not download %s for %s.\n", vtag, plat);
        explain_missing_release(vtag, filename);
        return 1;
    }

    // Verify the downloaded file is a real archive, not a 404 HTML page.
    // Valid archives are at least 10KB; GitHub 404 pages are ~10-20KB HTML
    // but tar.gz/zip archives for Aether are always >100KB.
    {
        FILE* af = fopen(archive, "rb");
        if (!af) {
            fprintf(stderr, "Error: could not download %s for %s.\n", vtag, plat);
            explain_missing_release(vtag, filename);
            return 1;
        }
        fseek(af, 0, SEEK_END);
        long asize = ftell(af);
        // Also check the first bytes for archive magic
        fseek(af, 0, SEEK_SET);
        unsigned char magic[4] = {0};
        if (fread(magic, 1, 4, af) < 4) { /* short read — magic stays zeroed */ }
        fclose(af);

        int is_gzip = (magic[0] == 0x1f && magic[1] == 0x8b);  // .tar.gz
        int is_zip  = (magic[0] == 'P' && magic[1] == 'K');     // .zip
        int is_xz   = (magic[0] == 0xFD && magic[1] == '7');    // .tar.xz

        if (!is_gzip && !is_zip && !is_xz) {
            remove(archive);
            fprintf(stderr, "Error: the download of %s for %s returned an error "
                            "page, not a release archive.\n", vtag, plat);
            explain_missing_release(vtag, filename);
            return 1;
        }
        if (asize < 1024) {
            remove(archive);
            fprintf(stderr, "Error: Downloaded archive is too small (%ld bytes), likely corrupt.\n", asize);
            return 1;
        }
    }

    // #3748, #3752: the archive must be the one the release lists, by its
    // signed SHA256SUMS or, for an older release, GitHub's sha256 digest,
    // before anything in it is unpacked, on every download path. The check
    // prints what it verified and what it could not.
    {
        char why[512];
        if (gh_verify_release_asset(AE_GITHUB_REPO, vtag, filename, archive, why, sizeof(why)) != 0) {
            remove(archive);
            fprintf(stderr, "Error: %s\n", why);
            return 1;
        }
    }

    mkdirs(ver_dir);
    printf("Extracting...\n");

    // The release archive contains a top-level directory (e.g. "release/").
    // Extract to a temp dir first, then move the contents into ver_dir.
    char tmp_dir[512];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/.aether/_tmp_install", home);
    mkdirs(tmp_dir);

    if (ae_extract(archive, tmp_dir) != 0) {
        fprintf(stderr, "Extraction failed.\n");
        remove(archive);
        return 1;
    }
    remove(archive);

    // Move extracted contents into ver_dir.
    // Release archives may have a single wrapper directory (e.g. "aether-v0.21.0-macos-arm64/")
    // OR may have bin/, lib/, share/, include/ directly at root. Handle both cases.
#ifdef _WIN32
    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "xcopy /E /Y /Q \"%s\\*\" \"%s\\\"", tmp_dir, ver_dir);
    if (system(cmd) != 0) {
        fprintf(stderr, "Error: Failed to copy installation files.\n");
        return 1;
    }
    snprintf(cmd, sizeof(cmd), "rmdir /S /Q \"%s\"", tmp_dir);
    if (system(cmd) != 0) { /* non-fatal: temp dir cleanup */ }
#else
    {
        char cmd[4096];
        // If there is exactly one top-level entry and it is a directory,
        // treat it as a wrapper and copy its contents. Otherwise copy
        // everything directly (the archive has bin/, lib/, etc. at root).
        snprintf(cmd, sizeof(cmd),
            "entries=$(ls '%s' | wc -l | tr -d ' '); "
            "single=$(ls -d '%s'/*/ 2>/dev/null | wc -l | tr -d ' '); "
            "if [ \"$entries\" = \"1\" ] && [ \"$single\" = \"1\" ]; then "
            "  src=$(ls -d '%s'/*/); cp -r \"$src\"* '%s/'; "
            "else "
            "  cp -r '%s'/* '%s/'; "
            "fi",
            tmp_dir, tmp_dir, tmp_dir, ver_dir, tmp_dir, ver_dir);
        if (system(cmd) != 0) {
            fprintf(stderr, "Error: Failed to copy installation files.\n");
            return 1;
        }
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp_dir);
        if (system(cmd) != 0) { /* non-fatal: temp dir cleanup */ }
    }
#endif

    // Verify the installation has the expected structure.
    // Releases should have bin/, lib/ or share/aether/ — if we only see
    // flat binaries, the extraction went wrong.
    {
        char probe[1024];
        int has_structure = 0;
        snprintf(probe, sizeof(probe), "%s/bin", ver_dir);
        if (dir_exists(probe)) has_structure = 1;
        snprintf(probe, sizeof(probe), "%s/lib", ver_dir);
        if (dir_exists(probe)) has_structure = 1;
        snprintf(probe, sizeof(probe), "%s/share/aether", ver_dir);
        if (dir_exists(probe)) has_structure = 1;
        if (!has_structure) {
            // Clean up the empty/broken install directory
#ifdef _WIN32
            snprintf(probe, sizeof(probe), "rmdir /S /Q \"%s\"", ver_dir);
#else
            snprintf(probe, sizeof(probe), "rm -rf '%s'", ver_dir);
#endif
            if (system(probe) != 0) { /* cleanup failed — non-fatal */ }
            fprintf(stderr, "Error: Installation of %s failed, no bin/, lib/, or share/ found.\n", vtag);
            fprintf(stderr, "This version may not have a release for %s.\n", plat);
            fprintf(stderr, "Available versions: ae version list\n");
            return 1;
        }
    }

    // #959: integrity-check the prebuilt runtime archive after extraction.
    // An interrupted/partial extract has been observed to leave a truncated
    // libaether.a whose symbols are undefined (U) instead of defined (T), so
    // every later `ae build` fails to link with nothing pointing at the cause.
    // Validate that the archive (canonical nested path, or the flat fallback
    // some packages ship) is a well-formed `ar` archive of plausible size; on
    // failure remove the install and tell the user to retry, rather than
    // leaving a landmine. Skipped when the package ships sources only (no
    // prebuilt archive present). The download itself was checked against its
    // sha256 digest before extraction (#3748); this catches an extraction cut
    // short, the truncation that actually corrupted a macOS install.
    {
        char arch_path[1024];
        snprintf(arch_path, sizeof(arch_path), "%s/lib/aether/libaether.a", ver_dir);
        if (!path_exists(arch_path))
            snprintf(arch_path, sizeof(arch_path), "%s/lib/libaether.a", ver_dir);
        if (path_exists(arch_path)) {
            FILE* lf = fopen(arch_path, "rb");
            int ok = 0;
            if (lf) {
                char hdr[8] = {0};
                size_t n = fread(hdr, 1, sizeof(hdr), lf);
                fseek(lf, 0, SEEK_END);
                long lsize = ftell(lf);
                fclose(lf);
                /* `ar` archives begin with the 8-byte magic "!<arch>\n" on
                 * every platform we ship (GNU/BSD/macOS ar). A complete
                 * runtime+stdlib archive is multi-megabyte; a truncated one
                 * falls well short of this conservative 64 KB floor. */
                ok = (n == sizeof(hdr) &&
                      memcmp(hdr, "!<arch>\n", sizeof(hdr)) == 0 &&
                      lsize > 65536);
            }
            if (!ok) {
                char rmc[1024];
#ifdef _WIN32
                snprintf(rmc, sizeof(rmc), "rmdir /S /Q \"%s\"", ver_dir);
#else
                snprintf(rmc, sizeof(rmc), "rm -rf '%s'", ver_dir);
#endif
                if (system(rmc) != 0) { /* cleanup failed — non-fatal */ }
                fprintf(stderr,
                    "Error: %s installed a corrupt runtime archive "
                    "(lib/.../libaether.a is truncated or not an `ar` archive).\n",
                    vtag);
                fprintf(stderr,
                    "The download or extraction was likely interrupted. "
                    "Re-run: ae version install %s\n", vtag);
                return 1;
            }
        }
    }

    // Prepare binaries for macOS Gatekeeper. Download + extract leaves the
    // binaries quarantined; without this step the first run of any binary
    // from the fresh install (including the self-invocation from
    // `ae version use`) hangs or gets SIGKILL'd by syspolicyd.
    {
        char bin_sub[1024];
        snprintf(bin_sub, sizeof(bin_sub), "%s/bin", ver_dir);
        if (dir_exists(bin_sub)) {
            macos_prepare_bin_dir(bin_sub);
        }
    }

    // #3899: a toolchain that cannot start is not installed, so `ae upgrade`
    // never switches to one. Removed as a corrupt archive is above.
    if (!toolchain_starts(ver_dir, vtag)) {
        char rmc[1024];
#ifdef _WIN32
        snprintf(rmc, sizeof(rmc), "rmdir /S /Q \"%s\"", ver_dir);
#else
        snprintf(rmc, sizeof(rmc), "rm -rf '%s'", ver_dir);
#endif
        if (system(rmc) != 0) { /* cleanup failed: non-fatal */ }
        return 1;
    }

    printf("Installed Aether %s → %s\n", vtag, ver_dir);
    printf("Switch to it with: ae version use %s\n", vtag);
    return 0;
}

// Determine where binaries live inside a version directory.
// Release archives may have a bin/ subdirectory or binaries at root.
static void resolve_version_bin_dir(const char* ver_dir, char* out, size_t outsz) {
    char probe[1024];
#ifdef _WIN32
    snprintf(probe, sizeof(probe), "%s\\bin\\aetherc" EXE_EXT, ver_dir);
    if (path_exists(probe)) { snprintf(out, outsz, "%s\\bin", ver_dir); return; }
    snprintf(probe, sizeof(probe), "%s\\bin\\ae" EXE_EXT, ver_dir);
    if (path_exists(probe)) { snprintf(out, outsz, "%s\\bin", ver_dir); return; }
    snprintf(out, outsz, "%s", ver_dir);
#else
    snprintf(probe, sizeof(probe), "%s/bin/aetherc" EXE_EXT, ver_dir);
    if (path_exists(probe)) { snprintf(out, outsz, "%s/bin", ver_dir); return; }
    snprintf(probe, sizeof(probe), "%s/bin/ae" EXE_EXT, ver_dir);
    if (path_exists(probe)) { snprintf(out, outsz, "%s/bin", ver_dir); return; }
    snprintf(out, outsz, "%s", ver_dir);
#endif
}

#ifdef _WIN32
/* #2529: see cmd_version_use. For each file in `src_bin`, moves
 * <dest_root>\bin\<name> to <name>.old (replacing an older .old). Returns
 * how many were moved. */
static int win_move_bin_aside(const char* src_bin, const char* dest_root) {
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", src_bin);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int moved = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char cur[1024], old[1100];
        snprintf(cur, sizeof(cur), "%s\\bin\\%s", dest_root, fd.cFileName);
        snprintf(old, sizeof(old), "%s.old", cur);
        if (GetFileAttributesA(cur) == INVALID_FILE_ATTRIBUTES) continue;
        DeleteFileA(old);
        if (MoveFileExA(cur, old, MOVEFILE_REPLACE_EXISTING)) moved++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return moved;
}

/* The copy failed: put back each moved file the copy did not replace. */
static void win_restore_bin(const char* src_bin, const char* dest_root) {
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", src_bin);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char cur[1024], old[1100];
        snprintf(cur, sizeof(cur), "%s\\bin\\%s", dest_root, fd.cFileName);
        snprintf(old, sizeof(old), "%s.old", cur);
        if (GetFileAttributesA(cur) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES)
            MoveFileExA(old, cur, 0);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* Deletes the bin\*.old files no process holds any more; the one this
 * process runs from stays until a later switch. */
static void win_delete_bin_leftovers(const char* dest_root) {
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\bin\\*.old", dest_root);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char path[1100];
        snprintf(path, sizeof(path), "%s\\bin\\%s", dest_root, fd.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
#endif

int cmd_version_use(const char* version) {
    if (!version_arg_ok(version)) return 1;   /* #3744 */
    char vtag[64];
    if (version[0] != 'v') snprintf(vtag, sizeof(vtag), "v%s", version);
    else { strncpy(vtag, version, sizeof(vtag) - 1); vtag[sizeof(vtag)-1] = '\0'; }

    const char* home = get_home_dir();
    char ver_dir[512];
    snprintf(ver_dir, sizeof(ver_dir), "%s/.aether/versions/%s", home, vtag);

    if (!dir_exists(ver_dir)) {
        fprintf(stderr, "Version %s is not installed.\n", vtag);
        fprintf(stderr, "Install it first: ae version install %s\n", vtag);
        return 1;
    }

    char src_bin[1024];
    resolve_version_bin_dir(ver_dir, src_bin, sizeof(src_bin));

#ifdef _WIN32
    // Backup the currently active version to versions/ before overwriting.
    // This preserves the initial install (e.g., v0.30.0 installed via install.sh
    // lives in ~/.aether/ directly, not in versions/).
    {
        char avpath_bak[512];
        snprintf(avpath_bak, sizeof(avpath_bak), "%s\\.aether\\active_version", home);
        FILE* avf_bak = fopen(avpath_bak, "r");
        if (avf_bak) {
            char cur_ver[64] = "";
            if (fgets(cur_ver, sizeof(cur_ver), avf_bak)) {
                char* nl = strchr(cur_ver, '\n');
                if (nl) *nl = '\0';
            }
            fclose(avf_bak);
            /* The pin goes into a robocopy command line: only a version (#3744). */
            if (cur_ver[0] && ae_version_ok(cur_ver)) {
                char cur_vtag[66];
                if (cur_ver[0] != 'v') snprintf(cur_vtag, sizeof(cur_vtag), "v%s", cur_ver);
                else { strncpy(cur_vtag, cur_ver, sizeof(cur_vtag) - 1); cur_vtag[sizeof(cur_vtag)-1] = '\0'; }
                char cur_ver_dir[512];
                snprintf(cur_ver_dir, sizeof(cur_ver_dir), "%s\\.aether\\versions\\%s", home, cur_vtag);
                if (!dir_exists(cur_ver_dir)) {
                    // Current version not in versions/ — back it up
                    char bak_cmd[2048];
                    char dest_root_bak[512];
                    snprintf(dest_root_bak, sizeof(dest_root_bak), "%s\\.aether", home);
                    mkdirs(cur_ver_dir);
                    snprintf(bak_cmd, sizeof(bak_cmd),
                        "robocopy \"%s\" \"%s\" /E /R:0 /W:0 /NFL /NDL /NJH /NJS /IS /IT /XD versions cache >nul 2>&1",
                        dest_root_bak, cur_ver_dir);
                    if (system(bak_cmd) != 0) { /* backup failed — non-fatal */ }
                }
            }
        }
    }

    // Copy the entire version directory to ~/.aether/ so lib/, include/,
    // share/ are available alongside bin/.
    char dest_root[512];
    snprintf(dest_root, sizeof(dest_root), "%s\\.aether", home);
    /* #2529: Windows refuses to overwrite a running executable, or a DLL it
     * has loaded, but lets either be renamed. bin/ae.exe is usually the
     * process running this command, so every file of the new version's bin/
     * that bin/ already has is moved aside to <name>.old first; the copy then
     * writes a fresh file, and the next switch deletes the .old ones that are
     * no longer in use. Without this, robocopy retried the locked ae.exe its
     * default 1,000,000 times, 30 s apart, with its output sent to nul. */
    /* A version laid out flat (no bin\, resolve_version_bin_dir) is copied
     * to the root, not into bin\: nothing there is overwritten, so nothing
     * is moved, and moving would leave bin\ without the files it had. */
    int moved = strcmp(src_bin, ver_dir) != 0 ? win_move_bin_aside(src_bin, dest_root) : 0;
    char cmd[2048];
    // robocopy /E copies all subdirectories; /R:0 /W:0 never waits on a file
    // it cannot copy; /NFL /NDL /NJH /NJS suppress output.
    snprintf(cmd, sizeof(cmd),
        "robocopy \"%s\" \"%s\" /E /R:0 /W:0 /NFL /NDL /NJH /NJS /IS /IT >nul 2>&1",
        ver_dir, dest_root);
    int rc = system(cmd);
    // robocopy returns 0-7 for success, >=8 for failure
    if (rc >= 8) {
        // Fall back to xcopy
        snprintf(cmd, sizeof(cmd),
            "xcopy /E /Y /Q \"%s\\*\" \"%s\\\"", ver_dir, dest_root);
        if (system(cmd) != 0) {
            if (moved) win_restore_bin(src_bin, dest_root);
            fprintf(stderr, "Failed to copy version files from %s to %s (robocopy exit %d): "
                            "a file there is in use or not writable.\n", ver_dir, dest_root, rc);
            return 1;
        }
    }
    win_delete_bin_leftovers(dest_root);
#else
    // Backup current version to versions/ before switching (preserves initial install)
    {
        char avpath_bak[512];
        snprintf(avpath_bak, sizeof(avpath_bak), "%s/.aether/active_version", home);
        FILE* avf_bak = fopen(avpath_bak, "r");
        if (avf_bak) {
            char cur_ver[64] = "";
            if (fgets(cur_ver, sizeof(cur_ver), avf_bak)) {
                char* nl = strchr(cur_ver, '\n'); if (nl) *nl = '\0';
            }
            fclose(avf_bak);
            /* The pin goes into a cp command line: only a version (#3744). */
            if (cur_ver[0] && ae_version_ok(cur_ver)) {
                char cur_vtag[64];
                if (cur_ver[0] != 'v') snprintf(cur_vtag, sizeof(cur_vtag), "v%s", cur_ver);
                else { strncpy(cur_vtag, cur_ver, sizeof(cur_vtag) - 1); cur_vtag[sizeof(cur_vtag)-1] = '\0'; }
                char cur_ver_dir[512];
                snprintf(cur_ver_dir, sizeof(cur_ver_dir), "%s/.aether/versions/%s", home, cur_vtag);
                if (!dir_exists(cur_ver_dir)) {
                    char bak_cmd[4096];
                    mkdirs(cur_ver_dir);
                    // Copy bin/, lib/, include/, share/ but NOT versions/ or cache/
                    snprintf(bak_cmd, sizeof(bak_cmd),
                        "cp -r \"%s/.aether/bin\" \"%s/\" 2>/dev/null; "
                        "cp -r \"%s/.aether/lib\" \"%s/\" 2>/dev/null; "
                        "cp -r \"%s/.aether/include\" \"%s/\" 2>/dev/null; "
                        "cp -r \"%s/.aether/share\" \"%s/\" 2>/dev/null; true",
                        home, cur_ver_dir, home, cur_ver_dir,
                        home, cur_ver_dir, home, cur_ver_dir);
                    if (system(bak_cmd) != 0) { /* backup failed — non-fatal */ }
                }
            }
        }
    }

    // Verify the source bin dir actually contains an `ae` binary before
    // we start mutating anything. This catches extraction-layout bugs
    // early rather than leaving the user with a half-switched install.
    {
        // src_bin is 1024 bytes; adding "/ae" + EXE_EXT (".exe" worst
        // case) + NUL needs 8 bytes of headroom over the source.
        char src_ae[1040];
        snprintf(src_ae, sizeof(src_ae), "%s/ae" EXE_EXT, src_bin);
        if (!path_exists(src_ae)) {
            fprintf(stderr, "Error: no ae binary at %s. The install for %s looks incomplete.\n", src_ae, vtag);
            fprintf(stderr, "Try reinstalling: ae version install %s\n", vtag);
            return 1;
        }
    }

    // POSIX: update ~/.aether/current symlink
    char current[512];
    snprintf(current, sizeof(current), "%s/.aether/current", home);
    remove(current);
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "ln -sf \"%s\" \"%s\"", ver_dir, current);
    if (system(cmd) != 0) {
        fprintf(stderr, "Failed to create symlink. Try manually:\n");
        fprintf(stderr, "  ln -sf %s %s\n", ver_dir, current);
        return 1;
    }

    // Copy binaries into ~/.aether/bin/. Previously this was a single
    // `cp -f "%s"/* "%s/" 2>/dev/null; true` which suppressed every
    // possible failure mode including a missing source or permissions
    // error. We now fail loudly and verify afterwards.
    char dest_bin[512];
    snprintf(dest_bin, sizeof(dest_bin), "%s/.aether/bin", home);
    snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\"", dest_bin);
    if (system(cmd) != 0) {
        fprintf(stderr, "Error: failed to create %s\n", dest_bin);
        return 1;
    }
    // Use a subshell with nullglob so an empty source (which shouldn't
    // happen after the verification above, but just in case) fails the
    // `cp` explicitly rather than trying to copy a literal "*".
    snprintf(cmd, sizeof(cmd),
        "/bin/sh -c 'set -e; for f in \"%s\"/*; do cp -f \"$f\" \"%s/\"; done'",
        src_bin, dest_bin);
    if (system(cmd) != 0) {
        fprintf(stderr, "Error: failed to copy binaries from %s to %s\n", src_bin, dest_bin);
        return 1;
    }

    // Verify the copy landed.
    {
        char dest_ae[1024];
        snprintf(dest_ae, sizeof(dest_ae), "%s/ae" EXE_EXT, dest_bin);
        if (!path_exists(dest_ae)) {
            fprintf(stderr, "Error: expected %s after copy, but it's not there.\n", dest_ae);
            return 1;
        }
    }

    // Prepare the binaries for macOS Gatekeeper (codesign + xattr clear).
    // Without this the next invocation of `ae` hangs or gets SIGKILL'd by
    // syspolicyd on first run. No-op on Linux.
    macos_prepare_bin_dir(dest_bin);

    // Sync lib/, include/, and share/ from the version directory to ~/.aether/
    // so that stale files left by a previous install.sh don't shadow the
    // version-managed files. The 'current' symlink alone is not enough because
    // toolchain discovery may resolve the parent directory first.
    //
    // We used to self-invoke the freshly copied ae with --sync-from as a
    // bootstrap for old-binary upgrades. On macOS that invocation hangs or
    // gets SIGKILL'd by Gatekeeper before syspolicyd finishes evaluating the
    // just-copied binary, leaving the user waiting minutes. The in-process
    // sync below does the same work, so we drop the self-invocation entirely.
    {
        char dest[512];
        const char* subdirs[] = {"lib", "include", "share"};
        for (int i = 0; i < 3; i++) {
            char src_sub[1024];
            snprintf(src_sub, sizeof(src_sub), "%s/%s", ver_dir, subdirs[i]);
            if (dir_exists(src_sub)) {
                snprintf(dest, sizeof(dest), "%s/.aether/%s", home, subdirs[i]);
                snprintf(cmd, sizeof(cmd),
                    "rm -rf \"%s\" && cp -r \"%s\" \"%s\"",
                    dest, src_sub, dest);
                if (system(cmd) != 0) {
                    fprintf(stderr, "Warning: failed to sync %s to %s\n", src_sub, dest);
                }
            }
        }
    }
#endif

    // Update active_version file so 'ae version list' shows the correct current
    // even if the symlink approach fails or on Windows.
    {
        char avpath[512];
#ifdef _WIN32
        snprintf(avpath, sizeof(avpath), "%s\\.aether\\active_version", home);
#else
        snprintf(avpath, sizeof(avpath), "%s/.aether/active_version", home);
#endif
        FILE* avf = fopen(avpath, "w");
        if (avf) {
            // Write version without 'v' prefix
            const char* v = (vtag[0] == 'v') ? vtag + 1 : vtag;
            fprintf(avf, "%s\n", v);
            fclose(avf);
        }
    }

    printf("Switched to Aether %s.\n", vtag);
    return 0;
}

// "ae version [list|install|use]"
// Read the active version from ~/.aether/active_version, fall back to compiled-in
static const char* get_active_version(void) {
    static char active[64];
    const char* home = get_home_dir();
    char avpath[512];
#ifdef _WIN32
    snprintf(avpath, sizeof(avpath), "%s\\.aether\\active_version", home);
#else
    snprintf(avpath, sizeof(avpath), "%s/.aether/active_version", home);
#endif
    FILE* f = fopen(avpath, "r");
    if (f) {
        if (fgets(active, sizeof(active), f)) {
            // Trim newline
            char* nl = strchr(active, '\n');
            if (nl) *nl = '\0';
            fclose(f);
            if (active[0]) return active;
        }
        fclose(f);
    }
    return AE_VERSION;
}

// Fetch the newest release tag (e.g. "v0.231.0") from GitHub into `out`.
// Returns 0 on success, non-zero on network/parse failure. GitHub returns
// releases newest-first, so the first "tag_name" is the latest — same
// scan cmd_version_list uses.
/* The tag goes into URLs, paths and the shell and PowerShell command lines
 * install and use build, sometimes run as root: one that is not a version
 * (ae_version_ok) is refused with -2, never passed on (#3744). */
static int fetch_latest_release_tag(char* out, size_t outlen) {
    char json_path[1024];
    if (!ae_private_temp_path(json_path, sizeof(json_path), "latest.json")) return -1;
    char url[768];
    snprintf(url, sizeof(url), "%s/repos/" AE_GITHUB_REPO "/releases?per_page=5", gh_api_base());
    if (ae_download_ex(url, json_path, 15) != 0) return -1;
    FILE* f = fopen(json_path, "r");
    if (!f) { remove(json_path); return -1; }
    char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    remove(json_path);
    buf[n] = '\0';
    char* p = strstr(buf, "\"tag_name\"");
    if (!p) return -1;
    p += 10;
    char* q = strchr(p, '"'); if (!q) return -1; q++;   // opening quote
    char* e = strchr(q, '"'); if (!e) return -1;         // closing quote
    size_t len = (size_t)(e - q);
    if (len == 0 || len >= outlen) return -1;
    memcpy(out, q, len);
    out[len] = '\0';
    if (!ae_version_ok(out)) {
        out[0] = '\0';
        return -2;
    }
    return 0;
}

/* What install and upgrade say when the latest release could not be had. */
static void report_latest_unknown(int rc) {
    if (rc == -2)
        fprintf(stderr, "GitHub named a latest release whose tag is not a version (letters, digits,\n"
                        "'.', '-', '_' and '+'); it was refused, not installed.\n");
    else
        fprintf(stderr, "Could not determine the latest release. Check your connection.\n");
}

/* Is `a` an older release than `b`? Both are dotted numbers, no leading v.
 * Compared field by field as integers: a string compare puts 0.552 above
 * 0.627 at the second field and would have reported an install 75 releases
 * behind as up to date. */
static int version_is_older(const char* a, const char* b) {
    while (a && b && *a && *b) {
        long x = strtol(a, NULL, 10);
        long y = strtol(b, NULL, 10);
        if (x != y) return x < y;
        const char* na = strchr(a, '.');
        const char* nb = strchr(b, '.');
        if (!na || !nb) return (!na && nb) ? 1 : 0;
        a = na + 1;
        b = nb + 1;
    }
    return 0;
}

/* Tell the reader when a newer release exists (#stale-install).
 *
 * `ae upgrade` has always worked; nothing ever said to run it. An install
 * sitting 75 releases behind reported itself healthy, because every check here
 * compares this binary against its own siblings, never against what has been
 * released. The cost of that is not abstract: an old stdlib silently answers
 * `ae run`, so a function added since resolves as "undefined" and the report
 * lands on whoever added it.
 *
 * Asked at most once a day and cached, because `ae version` should not need
 * the network to answer. Every failure is silent: offline, rate-limited, or a
 * cache that cannot be written all leave the output exactly as it was. */
void ae_report_newer_release(FILE* out) {
    const char* home = getenv("HOME");
    if (!home || !home[0]) return;

    char cache_dir[1024], cache[1200];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.aether/cache", home);
    snprintf(cache, sizeof(cache), "%s/latest_release", cache_dir);

    char latest[64] = {0};
    struct stat st;
    int fresh = stat(cache, &st) == 0 && (time(NULL) - st.st_mtime) < 24 * 60 * 60;

    if (fresh) {
        FILE* f = fopen(cache, "r");
        if (f) {
            if (fgets(latest, sizeof(latest), f)) {
                char* nl = strchr(latest, '\n');
                if (nl) *nl = '\0';
            }
            fclose(f);
        }
    } else {
        /* A failed attempt is cached as an empty file, so the 24h gate covers
         * attempts and not just successes. Without that, a network that never
         * answers would be re-dialled on every single compile failure, and the
         * connect timeout would be charged to each one. */
        int ok = fetch_latest_release_tag(latest, sizeof(latest)) == 0;
        FILE* f = fopen(cache, "w");
        if (f) { if (ok) fprintf(f, "%s\n", latest); fclose(f); }
        if (!ok) return;
    }

    const char* lv = (latest[0] == 'v') ? latest + 1 : latest;
    if (!lv[0] || !version_is_older(AE_VERSION, lv)) return;

    fprintf(out, "\nA newer release is available: %s (this is %s).\n", lv, AE_VERSION);
    fprintf(out, "  `ae upgrade` installs it. Until then `ae run` resolves the\n");
    fprintf(out, "  stdlib from %s, so anything added since is undefined here.\n",
            AE_VERSION);
}

// "ae install [<version>]" — install a release into ~/.aether/versions/.
// With no version, resolves and installs the latest. A discoverable
// top-level alias for "ae version install" (matches rustup/nvm muscle
// memory). Does NOT switch the active version — that's "ae use <v>" or
// "ae upgrade".
int cmd_install(int argc, char** argv) {
    if (argc >= 1 && argv[0] && argv[0][0]) {
        return cmd_version_install(argv[0]);
    }
    char latest[64];
    printf("Resolving latest release...\n");
    int lrc = fetch_latest_release_tag(latest, sizeof(latest));
    if (lrc != 0) {
        report_latest_unknown(lrc);
        fprintf(stderr, "Name a version instead: ae install <v>\n");
        fprintf(stderr, "('ae version list' shows what's available.)\n");
        return 1;
    }
    return cmd_version_install(latest);
}

// "ae upgrade" / "ae update" — install the latest release and switch to it.
// The one-shot "get me the newest Aether" command; a no-op (with a notice)
// when already current.
int cmd_upgrade(void) {
    char latest[64];
    printf("Checking for the latest release...\n");
    int lrc = fetch_latest_release_tag(latest, sizeof(latest));
    if (lrc != 0) {
        report_latest_unknown(lrc);
        return 1;
    }
    const char* latest_ver = (latest[0] == 'v') ? latest + 1 : latest;
    const char* active = get_active_version();   // no leading 'v'
    if (active && strcmp(active, latest_ver) == 0) {
        printf("Already on the latest version (%s).\n", latest);
        return 0;
    }
    printf("Upgrading %s -> %s\n", (active && active[0]) ? active : "(unknown)", latest);
    int rc = cmd_version_install(latest);
    if (rc != 0) return rc;
    return cmd_version_use(latest);
}

/* The version of the aetherc this ae would actually run, or NULL when it
 * cannot be asked. Reading it matters because aetherc is what performs the
 * codegen: an `ae` from one install beside an `aetherc` from another is the
 * failure #1602 describes, and nothing in the CLI used to reveal it. */
static const char* probe_compiler_version(const char* aetherc_path) {
    static char ver[64];
    ver[0] = '\0';
    if (!aetherc_path || !aetherc_path[0]) return NULL;

    /* The null device and the pipe API are both platform-spelled: on Windows
     * popen() goes through cmd.exe, which does not know `/dev/null` and prints
     * "The system cannot find the path specified." onto our own output. */
    char cmd[2200];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "\"%s\" --version 2>NUL", aetherc_path);
    FILE* pipe = _popen(cmd, "r");
#else
    snprintf(cmd, sizeof(cmd), "\"%s\" --version 2>/dev/null", aetherc_path);
    FILE* pipe = popen(cmd, "r");
#endif
    if (!pipe) return NULL;
    char line[256];
    if (fgets(line, sizeof(line), pipe)) {
        /* "Aether Compiler v0.547.0" */
        const char* v = strchr(line, 'v');
        while (v && !(v[1] >= '0' && v[1] <= '9')) v = strchr(v + 1, 'v');
        if (v) {
            size_t n = 0;
            v++;
            while (v[n] && (v[n] == '.' || (v[n] >= '0' && v[n] <= '9')) && n + 1 < sizeof(ver)) {
                ver[n] = v[n];
                n++;
            }
            ver[n] = '\0';
        }
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
    return ver[0] ? ver : NULL;
}

/* ---- ae version doctor -------------------------------------------------
 *
 * `ae --version` prints what the toolchain SAYS it is. It never invokes the
 * compiler, so it reports a healthy toolchain on an install that cannot
 * build anything -- a split where `ae` and `aetherc` come from different
 * builds is visible there, but a missing header or a truncated stdlib is
 * not. The doctor's last and most important check is therefore an actual
 * compile: everything above it can pass while the install is unusable.
 *
 * Checks, each independent so one failure does not hide the next:
 *   1. toolchain agreement  -- ae vs the aetherc it resolves
 *   2. the version pin      -- active_version vs this binary, and whether
 *                              `current` resolves to something installed
 *   3. shadowing            -- other `ae` binaries earlier on PATH, and a
 *                              populated ~/.aether/bin that is NOT on PATH
 *                              (inert until something re-adds it, then it
 *                              silently wins)
 *   4. install completeness -- the public headers a cross-compile needs
 *   5. a real compile       -- the only check that cannot lie
 *
 * Report-only by default. `--fix` repairs what is safely repairable and
 * says what it did; it never touches anything a rebuild would recreate.
 */

/* `fixable` counts findings this command COULD repair on its own; `fixed`
 * counts the ones it did. Tracking both is what lets the summary distinguish
 * "--fix declined by design" from "--fix tried and failed" -- a run that
 * simply reported "3 problem(s) found" after --fix left users unable to tell
 * which had happened. */
typedef struct { int problems; int fixed; int fixable; int do_fix; } DoctorState;

static void doc_ok(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("  [ ok ] "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
}
static void doc_warn(DoctorState* d, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("  [warn] "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
    d->problems++;
}
static void doc_fail(DoctorState* d, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("  [FAIL] "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
    d->problems++;
}
static void doc_hint(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("         "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
}

/* Does `path` name an existing directory? */
static int doc_is_dir(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
static int doc_is_file(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* Count the entries in a directory (0 for missing/empty). */
static int doc_dir_entries(const char* path) {
    DIR* dir = opendir(path);
    if (!dir) return 0;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(dir))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        n++;
    }
    closedir(dir);
    return n;
}

/* ---- installed-version enumeration, shared by list / remove / gc --------
 *
 * `ae version list` asks GitHub what exists and marks the ones it finds
 * locally, which answers "what could I install?" and never "what did I
 * install?" -- on a box whose installs have aged out of the release window
 * the two sets do not intersect at all and every Status is blank. remove and
 * gc need the local side, so it lives here.
 */

#define AE_MAX_VERSIONS 512

typedef struct {
    char tag[64];   /* "v0.601.0" -- the directory name */
    char ver[64];   /* "0.601.0"  -- the tag without its v */
} InstalledVersion;

/* Numeric, component-wise. A plain strcmp puts v0.9.0 above v0.10.0, which
 * for `gc --keep N` means deleting the wrong releases -- the reason this is
 * not a sort(1) call. Returns <0, 0, >0 like strcmp. */
static int ae_vercmp(const char* a, const char* b) {
    while (*a || *b) {
        long na = 0, nb = 0;
        while (*a >= '0' && *a <= '9') { na = na * 10 + (*a - '0'); a++; }
        while (*b >= '0' && *b <= '9') { nb = nb * 10 + (*b - '0'); b++; }
        if (na != nb) return (na < nb) ? -1 : 1;
        /* skip one separator on each side */
        if (*a == '.') a++;
        if (*b == '.') b++;
        if (!*a && !*b) break;
        if (!*a) return -1;
        if (!*b) return 1;
    }
    return 0;
}

/* Fill `out` with the installed versions, newest first. Returns the count. */
static int ae_list_installed(InstalledVersion* out, int max) {
    const char* home = get_home_dir();
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/.aether/versions", home);
    DIR* d = opendir(dir);
    if (!d) return 0;

    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] != 'v') continue;

        /* A name that does not fit is not a version this could have
         * installed, and a truncated one names a different directory and a
         * different version than the one on disk: skipped rather than
         * reported under a shortened name. */
        char full[1200];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
        if (!doc_is_dir(full)) continue;

        int tn = snprintf(out[n].tag, sizeof(out[n].tag), "%s", e->d_name);
        if (tn < 0 || (size_t)tn >= sizeof(out[n].tag)) continue;
        int vn = snprintf(out[n].ver, sizeof(out[n].ver), "%s", e->d_name + 1);
        if (vn < 0 || (size_t)vn >= sizeof(out[n].ver)) continue;
        n++;
    }
    closedir(d);

    /* newest first */
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (ae_vercmp(out[i].ver, out[j].ver) < 0) {
                InstalledVersion t = out[i]; out[i] = out[j]; out[j] = t;
            }
        }
    }
    return n;
}

/* The version `current` resolves to, or "" when there is no symlink. Kept
 * separate from the pin: the two can disagree, and removal has to refuse
 * either.
 *
 * Always "" on Windows, and correctly so -- there is no `current` symlink
 * there, because `ae version use` copies into ~/.aether/bin/ instead. The
 * active version is still protected on Windows: `use` writes
 * ~/.aether/active_version on every platform, and the pin guard reads it. */
static const char* ae_current_version(void) {
    static char cur[64];
    cur[0] = '\0';
    const char* home = get_home_dir();
    char link[1024];
    snprintf(link, sizeof(link), "%s/.aether/current", home);
#ifndef _WIN32
    char target[1024];
    ssize_t k = readlink(link, target, sizeof(target) - 1);
    if (k > 0) {
        target[k] = '\0';
        const char* slash = strrchr(target, '/');
        const char* base = slash ? slash + 1 : target;
        if (base[0] == 'v') snprintf(cur, sizeof(cur), "%s", base + 1);
    }
#endif
    return cur;
}

/* Recursively delete a directory. Returns the bytes reclaimed. */
static long long ae_rm_rf(const char* path) {
    long long freed = 0;
    DIR* d = opendir(path);
    if (!d) {
        struct stat st;
        if (stat(path, &st) == 0) {
            freed = (long long)st.st_size;
            remove(path);
        }
        return freed;
    }
    struct dirent* e;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char child[2048];
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            freed += ae_rm_rf(child);
        } else {
            /* st_blocks is what the filesystem actually gave back; st_size
             * over-reports a sparse or hardlinked file. Hardlinks matter
             * here: with a deduplicated store (#1783) removing one of two
             * links frees nothing, and reporting st_size would claim
             * otherwise. */
            if (lstat(child, &st) == 0 && st.st_nlink <= 1) {
                freed += (long long)st.st_size;
            }
            remove(child);
        }
    }
    closedir(d);
    rmdir(path);
    return freed;
}

static void ae_print_reclaimed(long long bytes) {
    if (bytes >= 1024LL * 1024LL) {
        printf("Reclaimed %.1f MB.\n", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes > 0) {
        printf("Reclaimed %lld bytes.\n", bytes);
    } else {
        printf("Reclaimed nothing (the files were shared with another "
               "install, or already gone).\n");
    }
}

/* Remove one installed version, refusing the one in use. `quiet` suppresses
 * the per-version line so gc can print its own summary. */
static int ae_remove_one(const char* ver, int quiet, long long* freed_out) {
    if (!version_arg_ok(ver)) return 1;   /* it names a directory to delete (#3744) */
    const char* home = get_home_dir();
    const char* cur = ae_current_version();
    const char* pin = get_active_version();

    if (cur && cur[0] && strcmp(cur, ver) == 0) {
        fprintf(stderr,
            "Refusing to remove %s: it is the version `current` points at.\n"
            "  Switch first, then remove:  ae version use <other>\n", ver);
        return 1;
    }
    if (pin && pin[0] && strcmp(pin, ver) == 0) {
        fprintf(stderr,
            "Refusing to remove %s: ~/.aether/active_version pins it.\n"
            "  Switch the pin first:  ae version use <other>\n", ver);
        return 1;
    }

    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/.aether/versions/v%s", home, ver);
    if (!doc_is_dir(dir)) {
        fprintf(stderr, "Not installed: %s\n", ver);
        return 1;
    }

    long long freed = ae_rm_rf(dir);
    if (freed_out) *freed_out += freed;
    if (!quiet) {
        printf("Removed %s.\n", ver);
        ae_print_reclaimed(freed);
    }
    return 0;
}

/* ---- content dedupe (#1783) --------------------------------------------
 *
 * The version store is ~70% byte-identical across releases, and ~20% of a
 * SINGLE version is duplicated between include/aether/ and share/aether/.
 * Compression is the wrong lever (a zip of all seven versions saves no more
 * than seven separate zips -- members compress independently), and a version
 * directory has to stay a real tree because one `ae run` opens ~18k paths
 * under it. Sharing is the lever: link identical files to one inode.
 *
 * Two mechanisms, in order of preference:
 *
 *   reflink  -- copy-on-write. Writing through one copy splits the extents,
 *               so a stray in-place write cannot corrupt a peer. btrfs, XFS
 *               with reflink=1, APFS.
 *   hardlink -- same saving, but peers share one inode, so a truncate-in-place
 *               write through ANY version corrupts every other version sharing
 *               that file. Safe here only because #1800 made every writer in
 *               this tree unlink-before-write (`cp -R` -> remove-then-copy,
 *               `install -m`); do not reintroduce a plain `cp -r` over an
 *               existing install.
 *
 * Neither is universal -- FAT has no hardlinks, Windows may need Developer
 * Mode, network mounts vary -- so every failure path here degrades to leaving
 * the file alone. Dedupe never fails a command; it just reclaims less.
 */

/* FNV-1a over the file contents, plus the size, as the identity key. A hash
 * collision would link two different files together, so candidates are
 * confirmed with a full byte comparison before anything is linked -- the hash
 * only narrows the field. */
static int ae_hash_file(const char* path, unsigned long long* out, long long* size_out) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    unsigned long long h = 1469598103934665603ULL;
    long long n = 0;
    char buf[65536];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < got; i++) {
            h ^= (unsigned char)buf[i];
            h *= 1099511628211ULL;
        }
        n += (long long)got;
    }
    fclose(f);
    *out = h;
    *size_out = n;
    return 1;
}

static int ae_files_identical(const char* a, const char* b) {
    FILE* fa = fopen(a, "rb");
    if (!fa) return 0;
    FILE* fb = fopen(b, "rb");
    if (!fb) { fclose(fa); return 0; }
    char ba[32768], bb[32768];
    int same = 1;
    for (;;) {
        size_t na = fread(ba, 1, sizeof(ba), fa);
        size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb) { same = 0; break; }
        if (na == 0) break;
        if (memcmp(ba, bb, na) != 0) { same = 0; break; }
    }
    fclose(fa);
    fclose(fb);
    return same;
}

typedef struct {
    char path[1024];
    unsigned long long hash;
    long long size;
    unsigned long long dev;
    unsigned long long ino;
    unsigned long nlink;
} DedupeFile;

#define AE_MAX_DEDUPE_FILES 40000
#define AE_DEDUPE_MIN_SIZE  4096   /* below this the inode overhead dominates */

static int ae_collect_files(const char* dir, DedupeFile* out, int* n, int max) {
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && *n < max) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char child[1024];
        if ((int)(strlen(dir) + strlen(e->d_name) + 2) > (int)sizeof(child)) continue;
        snprintf(child, sizeof(child), "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) continue;          /* never rewrite a symlink */
        if (S_ISDIR(st.st_mode)) { ae_collect_files(child, out, n, max); continue; }
        if (!S_ISREG(st.st_mode)) continue;
        if (st.st_size < AE_DEDUPE_MIN_SIZE) continue;
        DedupeFile* f = &out[*n];
        snprintf(f->path, sizeof(f->path), "%s", child);
        f->size  = (long long)st.st_size;
        f->dev   = (unsigned long long)st.st_dev;
        f->ino   = (unsigned long long)st.st_ino;
        f->nlink = (unsigned long)st.st_nlink;
        f->hash  = 0;
        (*n)++;
    }
    closedir(d);
    return 1;
}

/* Are these two files already sharing their storage?
 *
 * The inode check upstream catches hardlinks, but a reflink gives the copy a
 * NEW inode -- identical content, distinct inode, extents shared. Without this
 * probe every run re-reflinks the same files and re-reports the same saving:
 * measured, a second run claimed 38.3 MB while `df` moved by 0 KB.
 *
 * Compares the first extent's physical offset via FIEMAP. Two files at the
 * same physical block share storage. Conservative in the right direction: on
 * any error it returns 0 ("not shared"), so we re-link something already
 * shared, which is wasteful but harmless -- never the reverse.
 */
static int ae_shares_extents(const char* a, const char* b) {
#if defined(__linux__)
    /* struct fiemap ends in a flexible array, so the extent buffer follows it
     * in one allocation. A struct with the array member inline would be a GNU
     * extension that clang rejects under -Werror, hence the byte buffer. */
    unsigned char buf[2][sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
    unsigned long long phys[2] = {0, 0};
    const char* paths[2];
    paths[0] = a;
    paths[1] = b;

    for (int i = 0; i < 2; i++) {
        int fd = open(paths[i], O_RDONLY);
        if (fd < 0) return 0;
        memset(buf[i], 0, sizeof(buf[i]));
        struct fiemap* fm = (struct fiemap*)buf[i];
        fm->fm_start = 0;
        fm->fm_length = ~0ULL;
        fm->fm_flags = 0;
        fm->fm_extent_count = 1;
        int rc = ioctl(fd, FS_IOC_FIEMAP, fm);
        close(fd);
        if (rc != 0 || fm->fm_mapped_extents < 1) return 0;
        phys[i] = fm->fm_extents[0].fe_physical;
    }
    unsigned long long pa = phys[0], pb = phys[1];
    if (pa == 0 || pb == 0) return 0;
    return pa == pb;
#elif defined(_WIN32)
    /* MinGW's stat() reports st_ino as 0 for EVERY file, so the inode check
     * upstream cannot recognise a hardlink dedupe itself created -- measured
     * on a real Win11 box, it re-linked and re-reported the same 37200 bytes
     * on run after run. GetFileInformationByHandle returns the true NTFS file
     * index, which does identify them. */
    HANDLE ha, hb;
    BY_HANDLE_FILE_INFORMATION ia, ib;
    int same = 0;
    ha = CreateFileA(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (ha == INVALID_HANDLE_VALUE) return 0;
    hb = CreateFileA(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hb == INVALID_HANDLE_VALUE) { CloseHandle(ha); return 0; }
    if (GetFileInformationByHandle(ha, &ia) &&
        GetFileInformationByHandle(hb, &ib)) {
        same = (ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                ia.nFileIndexHigh == ib.nFileIndexHigh &&
                ia.nFileIndexLow  == ib.nFileIndexLow);
    }
    CloseHandle(ha);
    CloseHandle(hb);
    return same;
#else
    /* Other platforms: no probe, so a CoW copy is not recognised as
     * already-shared and a repeat run re-links files it had already shared --
     * wasteful and over-reported, but never incorrect (content is unaffected
     * and the space stays reclaimed). Hardlinks are still caught by the inode
     * check upstream, where st_ino is meaningful. Deliberately conservative:
     * claiming two files share when they do not would silently skip real
     * dedupe, which is the worse error. */
    (void)a; (void)b;
    return 0;
#endif
}

/* Replace `dup` with a link to `keep`. Writes to a temp name in the same
 * directory and renames over the target, so an interrupted dedupe leaves the
 * original file intact rather than a half-written one. Returns 1 on success. */
static int ae_link_over(const char* keep, const char* dup, int* used_reflink) {
    /* Only the Linux reflink path ever sets this; macOS and Windows hardlink
     * unconditionally (see below), so the parameter is otherwise unread. */
    (void)used_reflink;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.aedd%d", dup, (int)getpid());
    remove(tmp);

#ifndef _WIN32
    /* Reflink first where we can recognise one afterwards, hardlink otherwise.
     *
     * Linux only, deliberately. macOS APFS does support clones (`cp -c`), but
     * ae_shares_extents has no probe for an existing clone -- st_blocks
     * accounting for APFS clones is not something this could verify without a
     * real APFS box -- and an unrecognised clone makes every run re-share and
     * re-report the same files, because a clone gets its own inode and so
     * defeats the inode check too. Hardlinks ARE recognised, so macOS takes
     * that path and stays idempotent. The trade is the mutation hazard, which
     * #1800 already closed by making every writer in this tree
     * unlink-before-write. Worth revisiting with an APFS box to measure.
     *
     * No plain-`cp` fallback on the reflink attempt: it would silently make a
     * full copy, saving nothing while reporting a saving. Failure here just
     * falls through to the hardlink below. */
#  ifndef __APPLE__
    char cmd[2600];
    snprintf(cmd, sizeof(cmd), "cp --reflink=always '%s' '%s' 2>/dev/null", keep, tmp);
    if (system(cmd) == 0) {
        struct stat st;
        if (stat(tmp, &st) == 0 && rename(tmp, dup) == 0) {
            if (used_reflink) *used_reflink = 1;
            return 1;
        }
    }
    remove(tmp);
#  endif

    if (link(keep, tmp) == 0) {
        if (rename(tmp, dup) == 0) return 1;
        remove(tmp);
    }
#else
    /* MoveFileExA(..., MOVEFILE_REPLACE_EXISTING), not remove-then-rename.
     * Windows rename() refuses to replace an existing destination, so the
     * obvious remove(dup) first -- which is what this did originally -- opens
     * a window where a failed rename leaves NO file at dup at all: the
     * original was already deleted and the temp gets cleaned up after. That
     * is data loss, and it is what the Windows leg caught as "dedupe altered
     * file content". MoveFileEx replaces in one step, so a failure leaves the
     * original untouched. Same primitive cache_publish uses for the same
     * reason (tools/ae_cache.c). */
    if (CreateHardLinkA(tmp, keep, NULL)) {
        if (MoveFileExA(tmp, dup, MOVEFILE_REPLACE_EXISTING)) return 1;
        remove(tmp);
    }
#endif
    return 0;
}

/* Deduplicate the whole store. Returns bytes reclaimed. */
static long long ae_dedupe_store(int dry_run, int verbose) {
    const char* home = get_home_dir();
    char root[1024];
    snprintf(root, sizeof(root), "%s/.aether/versions", home);
    if (!doc_is_dir(root)) {
        printf("No version store at %s.\n", root);
        return 0;
    }

    DedupeFile* files = (DedupeFile*)malloc(sizeof(DedupeFile) * AE_MAX_DEDUPE_FILES);
    if (!files) {
        fprintf(stderr, "dedupe: out of memory\n");
        return 0;
    }
    int n = 0;
    ae_collect_files(root, files, &n, AE_MAX_DEDUPE_FILES);
    if (n == 0) { free(files); return 0; }
    if (n >= AE_MAX_DEDUPE_FILES) {
        printf("Note: only the first %d files were considered.\n", n);
    }

    printf("Scanning %d file(s) >= %d bytes...\n", n, AE_DEDUPE_MIN_SIZE);
    for (int i = 0; i < n; i++) {
        long long sz = 0;
        if (!ae_hash_file(files[i].path, &files[i].hash, &sz)) files[i].hash = 0;
    }

    /* Group by (size, hash). O(n^2) over ~5k eligible files is a fraction of a
     * second and keeps this dependency-free; a sort would be faster but this
     * runs once, by hand. */
    long long freed = 0;
    int linked = 0, reflinked = 0;
    for (int i = 0; i < n; i++) {
        if (files[i].hash == 0) continue;
        for (int j = i + 1; j < n; j++) {
            if (files[j].hash == 0) continue;
            if (files[j].size != files[i].size) continue;
            if (files[j].hash != files[i].hash) continue;
            /* Already the same inode -- hardlinked on an earlier run.
             *
             * ino == 0 does NOT mean "same file": MinGW's stat() reports
             * st_ino as 0 for EVERY file, so without that guard this test
             * matched every candidate pair and dedupe silently found nothing
             * on all three Windows legs while reporting success. Verified on
             * a real Win11 box: two distinct files both give dev=2 ino=0. */
            if (files[i].ino != 0 && files[j].ino != 0 &&
                files[j].dev == files[i].dev && files[j].ino == files[i].ino) {
                files[j].hash = 0;
                continue;
            }
            /* ...or already reflinked, which keeps distinct inodes */
            if (ae_shares_extents(files[i].path, files[j].path)) {
                files[j].hash = 0;
                continue;
            }
            /* Hardlinks cannot cross devices, and neither can a reflink. Safe
             * to trust even where st_ino is not: a wrong dev here only skips
             * a link that would have failed anyway. */
            if (files[j].dev != files[i].dev) continue;
            if (!ae_files_identical(files[i].path, files[j].path)) continue;

            if (verbose) {
                printf("  %s\n    <- %s\n", files[i].path, files[j].path);
            }
            if (dry_run) {
                freed += files[i].size;
                linked++;
                files[j].hash = 0;
                continue;
            }
            int rf = 0;
            if (ae_link_over(files[i].path, files[j].path, &rf)) {
                freed += files[i].size;
                linked++;
                if (rf) reflinked++;
                files[j].hash = 0;
            } else if (linked == 0 && reflinked == 0) {
                /* First attempt failed: neither mechanism is available here
                 * (FAT, a restricted Windows account, an odd mount). Say so
                 * once and stop rather than repeating the failure 5000 times. */
                printf("This filesystem supports neither reflinks nor hardlinks "
                       "here; nothing to do.\n");
                free(files);
                return 0;
            }
        }
    }
    free(files);

    if (linked == 0) {
        printf("No duplicate content found.\n");
        return 0;
    }
    if (dry_run) {
        printf("%d duplicate file(s) could be shared, reclaiming %.1f MB.\n",
               linked, (double)freed / (1024.0 * 1024.0));
        return 0;
    }
    printf("Shared %d file(s)", linked);
    if (reflinked > 0 && reflinked < linked) {
        printf(" (%d by reflink, %d by hardlink)", reflinked, linked - reflinked);
    } else if (reflinked > 0) {
        printf(" by reflink");
    } else {
        printf(" by hardlink");
    }
    printf(".\n");
    /* `du` disagrees with both mechanisms, in opposite directions, so say
     * which one ran rather than leaving the user to reconcile the numbers:
     * du counts a hardlinked inode once (so it drops), but counts every
     * reflinked file at full size (so it does not move at all, even though
     * the space really did come back off the device -- measured). */
    if (reflinked > 0) {
        printf("Note: these are copy-on-write reflinks, so `du` will still "
               "report the old size;\n      the space is genuinely free "
               "(check with `df`).\n");
    }
    return freed;
}

int cmd_version_remove(int argc, char** argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: ae version remove <version> [<version>...]\n");
        return 1;
    }
    int rc = 0;
    long long freed = 0;
    int removed = 0;
    for (int i = 0; i < argc; i++) {
        const char* v = argv[i][0] == 'v' ? argv[i] + 1 : argv[i];
        if (ae_remove_one(v, argc > 1, &freed) == 0) removed++;
        else rc = 1;
    }
    if (argc > 1 && removed > 0) {
        printf("Removed %d version(s).\n", removed);
        ae_print_reclaimed(freed);
    }
    return rc;
}

int cmd_version_gc(int keep, int dry_run, int dedupe) {
    InstalledVersion iv[AE_MAX_VERSIONS];
    int n = ae_list_installed(iv, AE_MAX_VERSIONS);
    if (n == 0) {
        printf("No installed versions found under ~/.aether/versions.\n");
        return 0;
    }

    const char* cur = ae_current_version();
    const char* pin = get_active_version();

    printf("%d installed version(s); keeping the newest %d%s.\n",
           n, keep, dry_run ? " (dry run, nothing will be removed)" : "");

    long long freed = 0;
    int removed = 0;
    for (int i = 0; i < n; i++) {
        int protected_by_current = (cur && cur[0] && strcmp(cur, iv[i].ver) == 0);
        int protected_by_pin     = (pin && pin[0] && strcmp(pin, iv[i].ver) == 0);
        const char* why = protected_by_current ? " (current)"
                        : protected_by_pin     ? " (pinned)"
                                               : "";

        if (i < keep || protected_by_current || protected_by_pin) {
            printf("  keep    %s%s\n", iv[i].tag, why);
            continue;
        }
        if (dry_run) {
            printf("  would remove %s\n", iv[i].tag);
            removed++;
            continue;
        }
        printf("  remove  %s\n", iv[i].tag);
        if (ae_remove_one(iv[i].ver, 1, &freed) == 0) removed++;
    }

    if (removed == 0) {
        printf("Nothing to remove.\n");
        if (dedupe) {
            printf("\n");
            ae_dedupe_store(dry_run, 0);
        }
        return 0;
    }
    if (dry_run) {
        printf("%d version(s) would be removed. Re-run without --dry-run.\n", removed);
        if (dedupe) {
            printf("\n");
            ae_dedupe_store(1, 0);
        }
        return 0;
    }
    printf("Removed %d version(s).\n", removed);
    ae_print_reclaimed(freed);
    if (dedupe) {
        printf("\n");
        freed += ae_dedupe_store(dry_run, 0);
    }
    return 0;
}

/* `ae version installed` -- the local half of `list`, always answerable. */
int cmd_version_installed(void) {
    InstalledVersion iv[AE_MAX_VERSIONS];
    int n = ae_list_installed(iv, AE_MAX_VERSIONS);
    if (n == 0) {
        printf("No versions installed under ~/.aether/versions.\n");
        return 0;
    }
    const char* cur = ae_current_version();
    const char* pin = get_active_version();

    printf("\nInstalled Aether versions (newest first):\n\n");
    printf("  %-16s  %s\n", "Version", "Status");
    printf("  %-16s  %s\n", "-------", "------");
    for (int i = 0; i < n; i++) {
        const char* status = "";
        if (cur && cur[0] && strcmp(cur, iv[i].ver) == 0)      status = "* current";
        else if (pin && pin[0] && strcmp(pin, iv[i].ver) == 0) status = "  pinned";
        printf("  %-16s  %s\n", iv[i].tag, status);
    }
    printf("\n%d installed. Remove with `ae version remove <v>` or "
           "`ae version gc --keep N`.\n\n", n);
    return 0;
}

int cmd_version_doctor(int do_fix) {
    DoctorState d = {0, 0, 0, do_fix};
    const char* home = get_home_dir();
    char path[2048];

    printf("Aether toolchain doctor\n\n");

    /* --- 1. ae vs aetherc ------------------------------------------- */
    printf("toolchain\n");
    char self[2048];
    if (get_exe_path(self, sizeof(self))) doc_ok("ae %s at %s", AE_VERSION, self);
    /* discover_toolchain() exits the process on a fatal install problem (a
     * missing MANIFEST, say). That is right for a build, and wrong here:
     * the doctor's whole shape is that each check runs even when an earlier
     * one failed, so a broken install would otherwise report ONE line and
     * stop -- hiding the compile probe, which is the check that matters
     * most. Probe it in a child first; if the child dies, report the
     * problem and carry on with the checks that do not need it. */
    {
        char self_probe[2048];
        if (get_exe_path(self_probe, sizeof(self_probe))) {
            char cmd[4096];
            snprintf(cmd, sizeof(cmd),
                     "\"%s\" --version >/dev/null 2>&1", self_probe);
            if (system(cmd) != 0) {
                doc_fail(&d, "this install is broken badly enough that `ae --version` fails");
                doc_hint("Usually a missing MANIFEST or stdlib under share/aether.");
                doc_hint("Reinstall: ae version install %s", AE_VERSION);
                /* discover_toolchain() would exit(1) on the same fault, so
                 * the remaining checks cannot run in THIS process. Report
                 * what is knowable without it and stop here deliberately,
                 * rather than being killed mid-report with no summary. */
                printf("\n%d problem(s) found.\n", d.problems);
                printf("The install is too broken to check further; "
                       "reinstall and re-run the doctor.\n");
                return 1;
            }
        }
    }
    discover_toolchain();
    if (!tc.compiler[0]) {
        doc_fail(&d, "no aetherc found; ae cannot compile anything");
        doc_hint("install one: ae version install %s", AE_VERSION);
    } else {
        const char* cver = probe_compiler_version(tc.compiler);
        if (!cver) {
            doc_warn(&d, "aetherc at %s did not report a version", tc.compiler);
        } else if (strcmp(cver, AE_VERSION) != 0) {
            doc_fail(&d, "split toolchain: ae is %s, aetherc is %s", AE_VERSION, cver);
            doc_hint("aetherc does the codegen, so the compiler in effect is %s.", cver);
            doc_hint("Reinstall so both come from one build.");
        } else {
            doc_ok("aetherc %s at %s", cver, tc.compiler);
        }
    }

    /* --- 2. the pin -------------------------------------------------- */
    /* Only meaningful for an INSTALLED toolchain. A dev tree resolves its
     * compiler next to its own binary and never consults the pin, and its
     * version is a working build that `ae version use` could not switch to
     * even if you wanted it -- there is no such release. Warning about a
     * disagreement here would be telling a developer to run a command that
     * cannot work, about a setting that does not govern them. */
    printf("\nversion pin\n");
    if (tc.dev_mode) {
        doc_ok("not applicable: this is a source tree, which ignores the pin");
    } else {
    const char* pinned = get_active_version();
    snprintf(path, sizeof(path), "%s/.aether/versions/v%s", home, pinned ? pinned : "");
    int pinned_installed = doc_is_dir(path);
    if (pinned && pinned[0] && strcmp(pinned, AE_VERSION) != 0) {
        doc_warn(&d, "active_version pins %s but this ae is %s", pinned, AE_VERSION);
        if (!pinned_installed) {
            doc_hint("and v%s is not installed under ~/.aether/versions.", pinned);
        }
        if (!pinned_installed) {
            /* The pin names a version that is not there, so it cannot be
             * honoured by anything. Rewriting it to this binary is
             * strictly an improvement and loses nothing. */
            d.fixable++;
            if (d.do_fix) {
                snprintf(path, sizeof(path), "%s/.aether/active_version", home);
                FILE* f = fopen(path, "w");
                if (f) {
                    fprintf(f, "%s\n", AE_VERSION);
                    fclose(f);
                    doc_hint("fixed: pin now reads %s", AE_VERSION);
                    d.fixed++;
                }
            } else {
                doc_hint("fix: run the doctor with --fix (the pinned version is not installed)");
            }
        } else {
            /* The pinned version IS installed, so the pin is a deliberate
             * choice between two real installs. Switching it is the user's
             * call, not a repair -- --fix deliberately leaves it alone. */
            doc_hint("v%s is installed, so this is a real choice between two", pinned);
            doc_hint("installs rather than a broken pin.");
            /* Only offer `use <this binary>` when that version is actually
             * installed. A locally built or hand-placed ae has no matching
             * release, so suggesting it would send the user at a command
             * that fails -- the same fault as recommending a version that
             * was never fetched. */
            snprintf(path, sizeof(path), "%s/.aether/versions/v%s", home, AE_VERSION);
            if (doc_is_dir(path)) {
                doc_hint("  ae version use %s      (to match this binary)", AE_VERSION);
            } else {
                doc_hint("(v%s is not an installed release, so the pin cannot", AE_VERSION);
                doc_hint(" be switched to it -- this ae was built or placed by hand.)");
            }
            doc_hint("  ae version use %s      (to run the pinned one)", pinned);
        }
    } else {
        doc_ok("active_version agrees with this binary (%s)", AE_VERSION);
    }
    }

    /* --- 3. shadowing ------------------------------------------------ */
    printf("\nshadowing\n");
    snprintf(path, sizeof(path), "%s/.aether/bin", home);
    int binents = doc_dir_entries(path);
    const char* envpath = getenv("PATH");
    int on_path = 0;
    if (envpath) {
        char needle[2048];
        snprintf(needle, sizeof(needle), "%s/.aether/bin", home);
        on_path = strstr(envpath, needle) != NULL;
    }
    /* The one that actually bites a developer: `ae` on PATH resolving to
     * something OTHER than the tree you are working in. You edit the
     * compiler, type `ae`, and test a months-old binary -- with no
     * indication that is what happened, because both are called ae and
     * both work. Checked in a dev tree specifically, where the mismatch is
     * expected to exist and is the whole problem; for an installed
     * toolchain the earlier version checks already cover it. */
    if (tc.dev_mode && envpath) {
        char probe[2048];
        const char* p = envpath;
        int reported = 0;
        while (*p && !reported) {
            const char* colon = strchr(p, ':');
            size_t len = colon ? (size_t)(colon - p) : strlen(p);
            if (len > 0 && len < sizeof(probe) - 8) {
                memcpy(probe, p, len);
                probe[len] = '\0';
                strncat(probe, "/ae", sizeof(probe) - strlen(probe) - 1);
                if (doc_is_file(probe)) {
                    /* Only interesting when it is NOT this tree's build. */
                    char mine[2048];
                    snprintf(mine, sizeof(mine), "%s/build/ae", tc.root);
                    if (strcmp(probe, mine) != 0) {
                        /* `ae --version` prints "ae 0.596.0 (...)", with no
                         * leading v, so the aetherc parser (which looks for
                         * v<digit>) returns nothing for it. Read the second
                         * field instead. */
                        char pv_buf[64]; pv_buf[0] = '\0';
                        {
                            char vcmd[2200];
                            snprintf(vcmd, sizeof(vcmd), "\"%s\" --version 2>/dev/null", probe);
                            FILE* vp = popen(vcmd, "r");
                            if (vp) {
                                char line[256];
                                if (fgets(line, sizeof(line), vp)) {
                                    if (sscanf(line, "ae %63[0-9.]", pv_buf) != 1) pv_buf[0] = '\0';
                                }
                                pclose(vp);
                            }
                        }
                        const char* pv = pv_buf[0] ? pv_buf : NULL;
                        doc_warn(&d, "`ae` on PATH is %s, not this tree's build",
                                 probe);
                        if (pv && strcmp(pv, AE_VERSION) != 0) {
                            doc_hint("It reports %s; this tree builds %s.", pv, AE_VERSION);
                        }
                        doc_hint("Typing `ae` here runs that one, so a change you just");
                        doc_hint("built is not what gets tested. Use ./build/ae, or put");
                        doc_hint("%s/build first on PATH.", tc.root);
                        reported = 1;
                    }
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
        if (!reported) doc_ok("`ae` on PATH is this tree's build");
    }

    if (binents > 0 && !on_path) {
        doc_warn(&d, "~/.aether/bin holds %d file(s) but is not on PATH", binents);
        doc_hint("Inert now, but it wins the moment anything puts it back on");
        doc_hint("PATH -- and it is not updated by `ae version use`.");
    } else if (binents == 0 && on_path) {
        doc_fail(&d, "~/.aether/bin is on PATH but empty");
        doc_hint("A shell that cached `ae` there fails with 'No such file or");
        doc_hint("directory'. Run `hash -r`, and drop the entry from your profile.");
    } else {
        doc_ok("no stale ~/.aether/bin shadow");
    }

    /* --- 4. install completeness ------------------------------------- */
    printf("\ninstall\n");
    int incomplete = 0;
    if (tc.root[0]) {
        /* The public embedder header. Its absence is invisible until a
         * cross-compile pulls runtime/libaether_caps.c, which includes it
         * by bare name -- the exact gap a release shipped with. */
        snprintf(path, sizeof(path), "%s/include/aether/libaether.h", tc.root);
        int have_pub = doc_is_file(path);
        if (!have_pub) {
            snprintf(path, sizeof(path), "%s/include/libaether.h", tc.root);
            have_pub = doc_is_file(path);
        }
        if (!have_pub) {
            doc_fail(&d, "libaether.h is missing from this install");
            doc_hint("Cross-compiling anything that links the runtime will fail");
            doc_hint("with \"'libaether.h' file not found\". Reinstall.");
            incomplete = 1;
        }
        snprintf(path, sizeof(path), "%s/share/aether/MANIFEST", tc.root);
        if (!doc_is_file(path)) {
            snprintf(path, sizeof(path), "%s/build/MANIFEST", tc.root);
            if (!doc_is_file(path)) {
                doc_warn(&d, "no MANIFEST found; building from runtime source will fail");
                incomplete = 1;
            }
        }
        if (!incomplete) doc_ok("public headers and MANIFEST present");
    } else {
        doc_warn(&d, "could not locate an install root to check");
    }

    /* --- 5. the check that cannot lie -------------------------------- */
    printf("\ncompile probe\n");
    if (!tc.compiler[0]) {
        doc_fail(&d, "skipped: no compiler to probe with");
    } else {
        char src[1024], exe[1024], cmd[4096];
        /* Written, compiled and run: in ae's private temp directory (#3745). */
        const char* tmp = ae_private_temp_dir();
        FILE* f = NULL;
        if (tmp && ae_private_temp_path(src, sizeof(src), "doctor_probe.ae") &&
            ae_private_temp_path(exe, sizeof(exe), "doctor_probe.out"))
            f = fopen(src, "w");
        if (!f) {
            doc_warn(&d, "could not write a probe program to %s", tmp ? tmp : "a private temp directory");
        } else {
            fprintf(f, "main() {\n    println(\"ok\")\n    return 0\n}\n");
            fclose(f);
            if (get_exe_path(self, sizeof(self))) {
                int cn = snprintf(cmd, sizeof(cmd),
                                  "\"%s\" build \"%s\" -o \"%s\" >/dev/null 2>&1",
                                  self, src, exe);
                /* A truncated command line is a different command. Running it
                 * would report on something other than the probe. */
                int rc = (cn > 0 && (size_t)cn < sizeof(cmd)) ? system(cmd) : -1;
                if (rc == 0 && doc_is_file(exe)) {
                    doc_ok("a real program compiles and links");
                } else {
                    doc_fail(&d, "the toolchain cannot compile a trivial program");
                    doc_hint("This is what `ae --version` cannot tell you: every");
                    doc_hint("check above can pass while the install is unusable.");
                    doc_hint("Reinstall: ae version install %s", AE_VERSION);
                }
            }
            remove(src);
            remove(exe);
        }
    }

    printf("\n");
    if (d.problems == 0) {
        printf("No problems found.\n");
        return 0;
    }
    if (d.fixed) printf("%d problem(s) found, %d fixed.\n", d.problems, d.fixed);
    else         printf("%d problem(s) found.\n", d.problems);

    if (!d.do_fix) {
        if (d.fixable) {
            printf("Re-run with --fix to repair what is safely repairable "
                   "(%d of %d).\n", d.fixable, d.problems);
        } else {
            printf("None of these are safely auto-repairable, so --fix would "
                   "not change them.\n");
            printf("Each one above carries the command or the decision it "
                   "needs.\n");
        }
    } else if (d.fixed == 0) {
        /* --fix ran and changed nothing. Say so explicitly: silence here
         * reads as "it tried and failed" when the truth is that repairing
         * these would mean guessing at the user's intent -- installing a
         * release, choosing between two real installs, or editing PATH. */
        printf("--fix repaired nothing: none of these are safely "
               "auto-repairable.\n");
        printf("They need a decision or an install, not a rewrite -- see the "
               "hints above.\n");
    }
    return 1;
}

void ae_version_subcommands(FILE* out) {
    fprintf(out, "Subcommands:\n");
    fprintf(out, "  ae version list              List all available releases\n");
    fprintf(out, "  ae version install <v>       Download and install a release\n");
    fprintf(out, "  ae version use <v>           Switch to an installed release\n");
    fprintf(out, "  ae version installed         List versions installed locally\n");
    fprintf(out, "  ae version remove <v>...     Remove installed version(s)\n");
    fprintf(out, "  ae version gc [--keep N]     Remove all but the newest N (default 2)\n");
    fprintf(out, "  ae version dedupe            Share identical files across versions\n");
    fprintf(out, "  ae version doctor [--fix]    Check the install, and compile a test program\n");
}

int cmd_version(int argc, char** argv) {
    if (argc == 0) {
        /* The BINARY's own version, compiled in. Printing the pin here (what
         * ~/.aether/active_version says) made a stale binary report whatever
         * the pin claimed, which is the whole of #1602's first defect. */
        printf("ae %s (Aether Language)\n", AE_VERSION);
        printf("Platform: %s\n", ae_platform_name());

        char self[2048];
        if (get_exe_path(self, sizeof(self))) {
            printf("Binary:   %s\n", self);
        }

        /* The compiler this ae resolves, and its version: that is the half
         * that does the codegen. */
        discover_toolchain();
        if (tc.compiler[0]) {
            const char* cver = probe_compiler_version(tc.compiler);
            printf("aetherc:  %s%s%s%s\n", tc.compiler,
                   cver ? " (" : "", cver ? cver : "", cver ? ")" : "");
            if (cver && strcmp(cver, AE_VERSION) != 0) {
                printf("\nWARNING: this ae is %s but the aetherc it would run is %s.\n",
                       AE_VERSION, cver);
                printf("         aetherc does the codegen, so the compiler in effect is %s.\n", cver);
                printf("         Reinstall so both come from one build.\n");
            }
        } else {
            printf("aetherc:  not found (ae cannot compile until it is installed)\n");
        }

        /* The pin, named as a pin and only when it disagrees. */
        const char* pinned = get_active_version();
        if (pinned && pinned[0] && strcmp(pinned, AE_VERSION) != 0) {
            printf("\nWARNING: ~/.aether/active_version pins %s, which is not this binary.\n",
                   pinned);
            printf("         `ae version use %s` switches the pinned install; this\n", pinned);
            printf("         binary keeps reporting and behaving as %s.\n", AE_VERSION);
        }

        ae_report_newer_release(stdout);

        printf("\n");
        ae_version_subcommands(stdout);
        return 0;
    }
    const char* sub = argv[0];
    if (strcmp(sub, "list") == 0)    return cmd_version_list();
    if (strcmp(sub, "install") == 0) {
        if (argc < 2) { fprintf(stderr, "Usage: ae version install <v>\n"); return 1; }
        return cmd_version_install(argv[1]);
    }
    if (strcmp(sub, "use") == 0) {
        if (argc < 2) { fprintf(stderr, "Usage: ae version use <v>\n"); return 1; }
        return cmd_version_use(argv[1]);
    }
    if (strcmp(sub, "installed") == 0) return cmd_version_installed();
    if (strcmp(sub, "dedupe") == 0) {
        int dry = 0, verbose = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--dry-run") == 0) { dry = 1; continue; }
            if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
                verbose = 1; continue;
            }
            fprintf(stderr, "ae version dedupe: unknown argument '%s'\n", argv[i]);
            fprintf(stderr, "Usage: ae version dedupe [--dry-run] [-v]\n");
            return 1;
        }
        long long f = ae_dedupe_store(dry, verbose);
        if (!dry && f > 0) ae_print_reclaimed(f);
        return 0;
    }
    if (strcmp(sub, "remove") == 0 || strcmp(sub, "rm") == 0) {
        return cmd_version_remove(argc - 1, argv + 1);
    }
    if (strcmp(sub, "gc") == 0) {
        int keep = 2;
        int dry = 0;
        int dedupe = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--dry-run") == 0) { dry = 1; continue; }
            if (strcmp(argv[i], "--dedupe") == 0) { dedupe = 1; continue; }
            if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) {
                keep = atoi(argv[++i]);
                if (keep < 1) {
                    fprintf(stderr, "ae version gc: --keep must be at least 1 "
                                    "(the active version is kept regardless)\n");
                    return 1;
                }
                continue;
            }
            fprintf(stderr, "ae version gc: unknown argument '%s'\n", argv[i]);
            fprintf(stderr, "Usage: ae version gc [--keep N] [--dedupe] [--dry-run]\n");
            return 1;
        }
        return cmd_version_gc(keep, dry, dedupe);
    }
    if (strcmp(sub, "doctor") == 0) {
        int do_fix = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--fix") == 0) do_fix = 1;
        }
        return cmd_version_doctor(do_fix);
    }
    // Internal: called by old ae binaries after copying new ae to ~/.aether/bin/
    // Syncs lib/, include/, share/ from a version directory to ~/.aether/
    if (strcmp(sub, "--sync-from") == 0) {
        if (argc < 2) return 1;
        const char* ver_dir = argv[1];
        const char* h = get_home_dir();
        const char* subdirs[] = {"lib", "include", "share"};
        for (int i = 0; i < 3; i++) {
            char src_sub[1024], dest[512], cmd[4096];
            snprintf(src_sub, sizeof(src_sub), "%s/%s", ver_dir, subdirs[i]);
            if (dir_exists(src_sub)) {
                snprintf(dest, sizeof(dest), "%s/.aether/%s", h, subdirs[i]);
                snprintf(cmd, sizeof(cmd),
                    "rm -rf \"%s\" && cp -r \"%s\" \"%s\"", dest, src_sub, dest);
                if (system(cmd) != 0) {
                    fprintf(stderr, "Warning: failed to sync %s to %s\n", src_sub, dest);
                }
            }
        }
        return 0;
    }
    // Fall-through: treat unknown sub as "ae version" (backward compat)
    printf("ae %s (Aether Language)\n", AE_VERSION);
    return 0;
}
